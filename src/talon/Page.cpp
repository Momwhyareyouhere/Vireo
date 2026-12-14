#include "talon/Page.h"

#include <algorithm>
#include <charconv>
#include <atomic>
#include <mutex>
#include <sstream>
#include <fstream>
#include <cstdio>
#include <cmath>
#include <chrono>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <iostream>

#include "talon/html/Parser.h"
#include "talon/paint/Gradient.h"
#include "talon/script/Engine.h"
#include "talon/script/DomBindings.h"
#include "talon/net/Cookies.h"
#include "talon/svg/Svg.h"
#include "talon/text/Encoding.h"

namespace talon {

namespace {

using Clock = std::chrono::steady_clock;

double millisecondsSince(Clock::time_point start)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

std::string textContent(const dom::Node& node)
{
    std::string text;
    for (const auto& child : node.children()) {
        if (child->isText())
            text += static_cast<const dom::Text&>(*child).data();
    }
    return text;
}

std::string escapeHtml(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    for (char c : text) {
        if (c == '<')
            out += "&lt;";
        else if (c == '&')
            out += "&amp;";
        else
            out += c;
    }
    return out;
}

// A stylesheet in document order: inline text, or a URL to fetch.
struct SheetSource {
    std::string text;
    std::optional<net::URL> url;
    const dom::Element* element = nullptr;
};

void gatherStylesheets(const dom::Node& node, const net::URL& base, std::vector<SheetSource>& out)
{
    if (node.isElement()) {
        const auto& element = static_cast<const dom::Element&>(node);
        if (element.tagName() == "style") {
            out.push_back({ textContent(element), std::nullopt, &element });
        } else if (element.tagName() == "link") {
            const std::string* rel = element.getAttribute("rel");
            const std::string* href = element.getAttribute("href");
            const std::string* media = element.getAttribute("media");
            bool isStylesheet = rel && rel->find("stylesheet") != std::string::npos && rel->find("alternate") == std::string::npos;
            bool isPrint = media && media->find("print") != std::string::npos && media->find("screen") == std::string::npos;
            if (isStylesheet && href && !isPrint) {
                if (auto url = net::URL::parse(*href, &base))
                    out.push_back({ {}, std::move(*url), &element });
            }
        }
    }
    for (const auto& child : node.children()) {
        if (child->isElement() && static_cast<const dom::Element&>(*child).tagName() == "template")
            continue;
        gatherStylesheets(*child, base, out);
    }
}

// The URL an <img> shows: src, or else the first srcset candidate.
std::optional<std::string> imageSource(const dom::Element& img)
{
    if (const std::string* src = img.getAttribute("src"); src && !src->empty())
        return *src;
    if (const std::string* srcset = img.getAttribute("srcset")) {
        std::string_view candidates = *srcset;
        size_t start = candidates.find_first_not_of(" \t\n");
        if (start == std::string_view::npos)
            return std::nullopt;
        size_t end = candidates.find_first_of(" \t\n,", start);
        return std::string(candidates.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start));
    }
    return std::nullopt;
}

// Runs fn(i) for i in [0, count) on a few threads.
template <typename Fn>
void parallelFor(size_t count, Fn fn)
{
    std::atomic<size_t> next { 0 };
    auto worker = [&] {
        for (size_t i = next++; i < count; i = next++)
            fn(i);
    };
    std::vector<std::jthread> threads;
    size_t workers = std::min<size_t>(std::max(1u, std::thread::hardware_concurrency()), count);
    for (size_t t = 1; t < workers; ++t)
        threads.emplace_back(worker);
    if (count > 0)
        worker();
}

const dom::Element* findElement(const dom::Node& node, std::string_view tag)
{
    if (node.isElement() && static_cast<const dom::Element&>(node).tagName() == tag)
        return static_cast<const dom::Element*>(&node);
    for (const auto& child : node.children()) {
        if (auto found = findElement(*child, tag))
            return found;
    }
    return nullptr;
}

std::string collapseWhitespace(std::string_view text)
{
    std::string out;
    bool space = false;
    for (char c : text) {
        if (c == ' ' || c == '\n' || c == '\t' || c == '\r' || c == '\f') {
            space = !out.empty();
        } else {
            if (space)
                out += ' ';
            out += c;
            space = false;
        }
    }
    return out;
}

bool contains(const layout::Rect& r, float x, float y)
{
    return x >= r.x && x < r.right() && y >= r.y && y < r.bottom();
}

// The deepest DOM node painted at (x, y): text fragments first, then boxes.
const dom::Node* hitTest(const layout::LayoutBox& box, float x, float y, float scrollY)
{
    if (box.fixed) { // laid out in viewport coordinates
        y -= scrollY;
        scrollY = 0;
    }
    if (box.kind == layout::LayoutBox::Kind::InlineRun) {
        for (const auto& line : box.lines) {
            for (const auto& f : line.fragments) {
                if (!contains(f.rect, x, y))
                    continue;
                if (f.box) {
                    if (auto inner = hitTest(*f.box, x, y, scrollY))
                        return inner;
                }
                return f.node;
            }
        }
        return nullptr;
    }
    // Positioned boxes paint on top, so they're hit first.
    for (bool positionedPass : { true, false }) {
        for (auto it = box.children.rbegin(); it != box.children.rend(); ++it) {
            if ((*it)->outOfFlow != positionedPass)
                continue;
            if (auto inner = hitTest(**it, x, y, scrollY))
                return inner;
        }
    }
    return contains(box.borderBox(), x, y) && box.styled ? box.styled->node : nullptr;
}

bool isAnchor(const dom::Node* node, std::string_view name)
{
    if (!node || !node->isElement())
        return false;
    const auto& e = static_cast<const dom::Element&>(*node);
    const std::string* id = e.getAttribute("id");
    const std::string* anchorName = e.tagName() == "a" ? e.getAttribute("name") : nullptr;
    return (id && *id == name) || (anchorName && *anchorName == name);
}

std::optional<float> findAnchor(const layout::LayoutBox& box, std::string_view name)
{
    if (box.styled && isAnchor(box.styled->node, name))
        return box.borderBox().y;
    for (const auto& line : box.lines) {
        for (const auto& f : line.fragments) {
            // Inline anchors (<span id=x>) have no box: check the text's ancestors.
            for (const dom::Node* n = f.node ? f.node->parent() : nullptr; n && n != (box.styled ? box.styled->node : nullptr); n = n->parent()) {
                if (isAnchor(n, name))
                    return line.rect.y;
            }
            if (f.box) {
                if (auto y = findAnchor(*f.box, name))
                    return y;
            }
        }
    }
    for (const auto& child : box.children) {
        if (auto y = findAnchor(*child, name))
            return y;
    }
    return std::nullopt;
}

} // namespace

class PageImages final : public layout::ImageSource {
public:
    explicit PageImages(net::URL base) : m_base(std::move(base)) {}

    std::shared_ptr<const gfx::Image> image(const dom::Element& img) const override
    {
        auto it = m_elements.find(&img);
        return it == m_elements.end() ? nullptr : find(it->second);
    }

    std::shared_ptr<const gfx::Image> backgroundImage(std::string_view cssValue) const override
    {
        if (cssValue.find("gradient(") != std::string_view::npos) {
            std::string key(cssValue);
            auto it = m_gradients.find(key);
            if (it == m_gradients.end())
                it = m_gradients.emplace(key, paint::gradientImage(cssValue)).first;
            return it->second;
        }
        auto url = resolveCss(cssValue);
        return url ? find(*url) : nullptr;
    }

    // URL of a CSS url() value, resolved against the page.
    std::optional<std::string> resolveCss(std::string_view cssValue) const
    {
        if (cssValue.empty() || cssValue == "none")
            return std::nullopt;
        auto raw = css::cssUrl(cssValue);
        if (!raw)
            return std::nullopt;
        auto url = net::URL::parse(*raw, &m_base);
        return url ? std::optional<std::string>(url->serialize(false)) : std::nullopt;
    }

    std::shared_ptr<const gfx::Image> find(const std::string& url) const
    {
        auto it = m_images.find(url);
        return it == m_images.end() ? nullptr : it->second;
    }

    net::URL m_base;
    std::unordered_map<const dom::Element*, std::string> m_elements; // <img> -> URL
    std::unordered_map<std::string, std::shared_ptr<const gfx::Image>> m_images;
    mutable std::unordered_map<std::string, std::shared_ptr<const gfx::Image>> m_gradients;
};

Page::Page(layout::FontProvider& fonts, const layout::Viewport& viewport)
    : m_fonts(fonts)
    , m_viewport(viewport)
{
}

Page::~Page() = default;

// ---------------------------------------------------------------------------
// Forms
// ---------------------------------------------------------------------------

namespace {

std::string lower(std::string_view s)
{
    std::string out(s);
    for (char& c : out)
        c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    return out;
}

const std::string& tagOf(const dom::Element& e) { return e.tagName(); }

std::string attribute(const dom::Element& e, std::string_view name)
{
    const std::string* v = e.getAttribute(name);
    return v ? *v : std::string {};
}

// input type, normalized ("text" for missing or unknown types).
std::string inputType(const dom::Element& e)
{
    std::string type = lower(attribute(e, "type"));
    static constexpr std::string_view known[] = {
        "text", "search", "email", "url", "tel", "password", "number", "date", "time", "datetime-local", "month", "week",
        "checkbox", "radio", "submit", "reset", "button", "hidden", "image", "file", "color", "range",
    };
    for (std::string_view k : known) {
        if (type == k)
            return type;
    }
    return "text";
}

bool isControl(const dom::Element& e)
{
    const std::string& tag = tagOf(e);
    return tag == "input" || tag == "textarea" || tag == "select" || tag == "button";
}

bool takesText(const dom::Element& e)
{
    if (tagOf(e) == "textarea")
        return true;
    if (tagOf(e) != "input")
        return false;
    std::string type = inputType(e);
    return type != "checkbox" && type != "radio" && type != "submit" && type != "reset" && type != "button"
        && type != "hidden" && type != "image" && type != "file" && type != "color" && type != "range";
}

bool isSubmitButton(const dom::Element& e)
{
    if (tagOf(e) == "button") {
        std::string type = lower(attribute(e, "type"));
        return type.empty() || type == "submit";
    }
    if (tagOf(e) == "input") {
        std::string type = inputType(e);
        return type == "submit" || type == "image";
    }
    return false;
}

bool isDisabled(const dom::Element& e)
{
    for (const dom::Node* n = &e; n; n = n->parent()) {
        if (n->isElement()) {
            const auto& el = static_cast<const dom::Element&>(*n);
            if (el.hasAttribute("disabled") && (isControl(el) || tagOf(el) == "fieldset" || tagOf(el) == "optgroup"))
                return true;
        }
    }
    return false;
}

std::string textOf(const dom::Node& node)
{
    std::string text;
    for (const auto& child : node.children()) {
        if (child->isText())
            text += static_cast<const dom::Text&>(*child).data();
        else
            text += textOf(*child);
    }
    return text;
}

std::string collapse(std::string_view text)
{
    std::string out;
    bool space = false;
    for (char c : text) {
        if (c == ' ' || c == '\n' || c == '\t' || c == '\r') {
            space = !out.empty();
        } else {
            if (space)
                out += ' ';
            out += c;
            space = false;
        }
    }
    return out;
}

void collectOptions(const dom::Node& node, std::vector<const dom::Element*>& out)
{
    for (const auto& child : node.children()) {
        if (!child->isElement())
            continue;
        const auto& e = static_cast<const dom::Element&>(*child);
        if (tagOf(e) == "option")
            out.push_back(&e);
        else if (tagOf(e) == "optgroup")
            collectOptions(e, out);
    }
}

std::string optionLabel(const dom::Element& option)
{
    if (const std::string* label = option.getAttribute("label"); label && !label->empty())
        return *label;
    return collapse(textOf(option));
}

std::string optionValue(const dom::Element& option)
{
    if (const std::string* value = option.getAttribute("value"))
        return *value;
    return collapse(textOf(option));
}

size_t previousCharacter(const std::string& s, size_t pos)
{
    if (pos == 0)
        return 0;
    --pos;
    while (pos > 0 && (static_cast<unsigned char>(s[pos]) & 0xC0) == 0x80)
        --pos;
    return pos;
}

size_t nextCharacter(const std::string& s, size_t pos)
{
    if (pos >= s.size())
        return s.size();
    ++pos;
    while (pos < s.size() && (static_cast<unsigned char>(s[pos]) & 0xC0) == 0x80)
        ++pos;
    return pos;
}

// application/x-www-form-urlencoded
std::string formEncode(std::string_view s)
{
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '*' || c == '-' || c == '.' || c == '_')
            out += static_cast<char>(c);
        else if (c == ' ')
            out += '+';
        else {
            out += '%';
            out += kHex[c >> 4];
            out += kHex[c & 0xF];
        }
    }
    return out;
}

} // namespace

// The current state of every form control on a page.
class PageForms final : public paint::ControlSource {
public:
    struct State {
        std::string value;
        bool checked = false;
        int selected = -1;
    };

    explicit PageForms(const dom::Document& document)
        : m_document(document)
    {
        indexIds(document);
    }

    // After scripts changed the document.
    void reindex()
    {
        m_ids.clear();
        indexIds(m_document);
    }

    State& state(const dom::Element& e) const
    {
        auto [it, inserted] = m_states.try_emplace(&e);
        if (inserted) {
            State& s = it->second;
            if (tagOf(e) == "textarea") {
                s.value = textOf(e);
            } else if (tagOf(e) == "select") {
                auto options = optionsOf(e);
                s.selected = options.empty() ? -1 : 0;
                for (size_t i = 0; i < options.size(); ++i) {
                    if (options[i]->hasAttribute("selected"))
                        s.selected = static_cast<int>(i);
                }
            } else {
                s.value = attribute(e, "value");
                s.checked = e.hasAttribute("checked");
            }
        }
        return it->second;
    }

    void reset(const dom::Element& e) { m_states.erase(&e); }

    std::vector<const dom::Element*> optionsOf(const dom::Element& select) const
    {
        std::vector<const dom::Element*> options;
        collectOptions(select, options);
        return options;
    }

    std::optional<paint::ControlView> view(const dom::Element& e) const override
    {
        paint::ControlView v;
        const std::string& tag = tagOf(e);
        bool isFocused = &e == focused;
        if (tag == "select") {
            auto options = optionsOf(e);
            int selected = state(e).selected;
            if (selected >= 0 && selected < static_cast<int>(options.size()))
                v.text = optionLabel(*options[static_cast<size_t>(selected)]);
            return v;
        }
        if (tag == "input") {
            std::string type = inputType(e);
            if (type == "checkbox" || type == "radio") {
                v.checked = state(e).checked;
                return v;
            }
            if (type == "submit" || type == "reset" || type == "button") {
                const std::string* value = e.getAttribute("value");
                v.text = value ? *value : type == "submit" ? "Submit" : type == "reset" ? "Reset" : "";
                return v;
            }
            if (type == "file") {
                v.text = "Choose File";
                return v;
            }
            if (type == "hidden" || type == "image")
                return std::nullopt;
        }
        if (tag != "input" && tag != "textarea")
            return std::nullopt;

        const State& s = state(e);
        v.focused = isFocused;
        if (s.value.empty() && !isFocused && e.hasAttribute("placeholder")) {
            v.text = attribute(e, "placeholder");
            v.placeholder = true;
            return v;
        }
        if (tag == "input" && inputType(e) == "password") {
            // One '*' per character; the caret moves with them.
            size_t characters = 0, before = 0;
            for (size_t i = 0; i < s.value.size(); ++i) {
                if ((static_cast<unsigned char>(s.value[i]) & 0xC0) != 0x80) {
                    if (i < caret)
                        ++before;
                    ++characters;
                }
            }
            v.text = std::string(characters, '*');
            v.caret = before;
            return v;
        }
        v.text = s.value;
        v.caret = std::min(caret, s.value.size());
        return v;
    }

    bool isFocused(const dom::Element& e) const override { return &e == focused; }

    const dom::Element* byId(std::string_view id) const
    {
        auto it = m_ids.find(std::string(id));
        return it == m_ids.end() ? nullptr : it->second;
    }

    const dom::Element* formOwner(const dom::Element& e) const
    {
        if (const std::string* form = e.getAttribute("form")) {
            const dom::Element* owner = byId(*form);
            return owner && tagOf(*owner) == "form" ? owner : nullptr;
        }
        for (const dom::Node* n = e.parent(); n; n = n->parent()) {
            if (n->isElement() && tagOf(static_cast<const dom::Element&>(*n)) == "form")
                return static_cast<const dom::Element*>(n);
        }
        return nullptr;
    }

    // Controls in tree order (optionally only those of one form).
    std::vector<const dom::Element*> controls(const dom::Element* form = nullptr) const
    {
        std::vector<const dom::Element*> out;
        auto walk = [&](auto& self, const dom::Node& n) -> void {
            if (n.isElement()) {
                const auto& e = static_cast<const dom::Element&>(n);
                if (isControl(e) && (!form || formOwner(e) == form))
                    out.push_back(&e);
            }
            for (const auto& child : n.children())
                self(self, *child);
        };
        walk(walk, m_document);
        return out;
    }

    const dom::Element* focused = nullptr;
    size_t caret = 0; // byte offset in the focused field's value

private:
    void indexIds(const dom::Node& n)
    {
        if (n.isElement()) {
            if (const std::string* id = static_cast<const dom::Element&>(n).getAttribute("id"))
                m_ids.emplace(*id, static_cast<const dom::Element*>(&n));
        }
        for (const auto& child : n.children())
            indexIds(*child);
    }

    const dom::Document& m_document;
    std::unordered_map<std::string, const dom::Element*> m_ids;
    mutable std::unordered_map<const dom::Element*, State> m_states;
};

void Page::repaint()
{
    if (m_layout)
        m_displayList = paint::buildDisplayList(*m_layout, m_fonts, m_images.get(), m_forms.get());
    updateScaledList();
}

bool Page::hover(float x, float y, float scrollY)
{
    x /= m_zoom;
    y /= m_zoom;
    scrollY /= m_zoom;
    if (!m_resolver || !m_styled || !m_resolver->hasHoverRules())
        return false;
    std::vector<const dom::Element*> chain;
    for (const dom::Node* node = x >= 0 ? hitNode(x, y, scrollY) : nullptr; node; node = node->parent()) {
        if (node->isElement())
            chain.push_back(static_cast<const dom::Element*>(node));
    }
    if (chain == m_hoverChain)
        return false;

    // Elements that started or stopped being hovered, if some rule cares.
    std::unordered_set<const dom::Element*> changed;
    auto note = [&](const std::vector<const dom::Element*>& from, const std::vector<const dom::Element*>& to) {
        for (const dom::Element* e : from) {
            if (std::find(to.begin(), to.end(), e) == to.end() && m_resolver->hoverMatters(*e))
                changed.insert(e);
        }
    };
    note(chain, m_hoverChain);
    note(m_hoverChain, chain);
    m_hoverChain = chain;
    m_resolver->setHovered(chain);
    if (changed.empty())
        return false;

    // Restyle the outermost changed elements' subtrees in place.
    using Change = css::StyleResolver::Change;
    Change change = Change::None;
    auto walk = [&](auto& self, css::StyledNode& node, const css::ComputedStyle* parent) -> void {
        if (change == Change::Structure)
            return;
        if (node.node->isElement() && changed.contains(static_cast<const dom::Element*>(node.node))) {
            change = std::max(change, m_resolver->restyle(node, parent));
            return;
        }
        for (auto& child : node.children)
            self(self, *child, &node.style);
    };
    walk(walk, *m_styled, nullptr);

    if (change == Change::Structure) {
        auto start = Clock::now();
        m_styled = m_resolver->resolve(*m_document);
        m_timings.style = millisecondsSince(start);
        relayout();
    } else if (change == Change::Layout) {
        relayout();
    } else if (change == Change::Paint) {
        repaint();
    }
    return change != Change::None;
}

const dom::Element* Page::elementById(std::string_view id) const { return m_forms ? m_forms->byId(id) : nullptr; }
const dom::Element* Page::focusedControl() const { return m_forms ? m_forms->focused : nullptr; }
bool Page::focusedControlTakesText() const { return focusedControl() && takesText(*focusedControl()); }

const dom::Node* Page::hitNode(float x, float y, float scrollY) const
{
    return m_layout ? hitTest(*m_layout, x, y, scrollY) : nullptr;
}

bool Page::isTextControlAt(float x, float y, float scrollY) const
{
    x /= m_zoom;
    y /= m_zoom;
    scrollY /= m_zoom;
    for (const dom::Node* n = hitNode(x, y, scrollY); n; n = n->parent()) {
        if (n->isElement() && isControl(static_cast<const dom::Element&>(*n)))
            return takesText(static_cast<const dom::Element&>(*n));
    }
    return false;
}

std::optional<layout::Rect> Page::cssElementRect(const dom::Element& element) const
{
    std::optional<layout::Rect> found;
    auto walk = [&](auto& self, const layout::LayoutBox& box) -> void {
        if (found)
            return;
        if (box.element() == &element) {
            found = box.borderBox();
            return;
        }
        for (const auto& child : box.children)
            self(self, *child);
        for (const auto& line : box.lines) {
            for (const auto& f : line.fragments) {
                if (f.box)
                    self(self, *f.box);
            }
        }
    };
    if (m_layout)
        walk(walk, *m_layout);
    if (found)
        return found;

    // An inline element has no box of its own: cover its text fragments.
    auto inside = [&](const dom::Node* node) {
        for (; node; node = node->parent()) {
            if (node == &element)
                return true;
        }
        return false;
    };
    auto unite = [&](auto& self, const layout::LayoutBox& box) -> void {
        for (const auto& line : box.lines) {
            for (const auto& f : line.fragments) {
                if (f.box) {
                    self(self, *f.box);
                } else if (inside(f.node)) {
                    if (!found) {
                        found = f.rect;
                    } else {
                        float x0 = std::min(found->x, f.rect.x), y0 = std::min(found->y, f.rect.y);
                        float x1 = std::max(found->right(), f.rect.right()), y1 = std::max(found->bottom(), f.rect.bottom());
                        found = layout::Rect { x0, y0, x1 - x0, y1 - y0 };
                    }
                }
            }
        }
        for (const auto& child : box.children)
            self(self, *child);
    };
    if (m_layout)
        unite(unite, *m_layout);
    return found;
}

Page::Interaction Page::click(float x, float y, float scrollY)
{
    x /= m_zoom;
    y /= m_zoom;
    scrollY /= m_zoom;
    if (!m_forms)
        return {};
    const dom::Node* hit = hitNode(x, y, scrollY);
    if (hit && m_bindings) {
        const dom::Node* target = hit->isElement() ? hit : hit->parent();
        if (target && !dispatchEvent(target, "click")) {
            Interaction handled;
            handled.prevented = true; // a script took care of it
            return handled;
        }
    }
    for (const dom::Node* n = hit; n; n = n->parent()) {
        if (!n->isElement())
            continue;
        const auto& e = static_cast<const dom::Element&>(*n);
        if (isControl(e))
            return activate(e);
        if (tagOf(e) == "label") {
            // A label acts on its control: for="id", or the control inside it.
            const dom::Element* control = nullptr;
            if (const std::string* target = e.getAttribute("for"))
                control = m_forms->byId(*target);
            if (!control) {
                for (const dom::Element* c : m_forms->controls()) {
                    for (const dom::Node* p = c->parent(); p && !control; p = p->parent()) {
                        if (p == &e)
                            control = c;
                    }
                    if (control)
                        break;
                }
            }
            if (control && isControl(*control))
                return activate(*control);
            return {};
        }
        if (tagOf(e) == "a" && e.hasAttribute("href"))
            break; // links are the caller's business
    }
    if (m_forms->focused) {
        blur();
        return { FormEffect::Changed };
    }
    return {};
}

Page::Interaction Page::activate(const dom::Element& control)
{
    if (isDisabled(control))
        return {};
    const std::string& tag = tagOf(control);
    auto focusOn = [&](size_t caret) {
        m_forms->focused = &control;
        m_forms->caret = caret;
    };

    if (tag == "input") {
        std::string type = inputType(control);
        if (type == "hidden")
            return {};
        if (type == "checkbox") {
            focusOn(0);
            auto& s = m_forms->state(control);
            s.checked = !s.checked;
            repaint();
            dispatchEvent(&control, "input");
            dispatchEvent(&control, "change");
            return { FormEffect::Changed };
        }
        if (type == "radio") {
            focusOn(0);
            // Checking one radio button unchecks the others in its group.
            std::string name = attribute(control, "name");
            const dom::Element* form = m_forms->formOwner(control);
            if (!name.empty()) {
                for (const dom::Element* other : m_forms->controls()) {
                    if (other != &control && tagOf(*other) == "input" && inputType(*other) == "radio"
                        && attribute(*other, "name") == name && m_forms->formOwner(*other) == form)
                        m_forms->state(*other).checked = false;
                }
            }
            m_forms->state(control).checked = true;
            repaint();
            dispatchEvent(&control, "input");
            dispatchEvent(&control, "change");
            return { FormEffect::Changed };
        }
        if (type == "reset") {
            if (const dom::Element* form = m_forms->formOwner(control)) {
                for (const dom::Element* c : m_forms->controls(form))
                    m_forms->reset(*c);
                repaint();
            }
            return { FormEffect::Changed };
        }
        if (type == "submit" || type == "image") {
            const dom::Element* form = m_forms->formOwner(control);
            if (!form)
                return {};
            Interaction result { FormEffect::Submit };
            result.request = submitWithEvent(*form, &control);
            std::string target = lower(control.hasAttribute("formtarget") ? attribute(control, "formtarget") : attribute(*form, "target"));
            result.newTab = target == "_blank";
            return result.request ? result : Interaction {};
        }
        if (type == "button" || type == "file" || type == "color" || type == "range") {
            focusOn(0);
            repaint();
            return { FormEffect::Changed };
        }
        focusOn(m_forms->state(control).value.size()); // text fields: caret at the end
        repaint();
        return { FormEffect::Changed };
    }
    if (tag == "textarea") {
        focusOn(m_forms->state(control).value.size());
        repaint();
        return { FormEffect::Changed };
    }
    if (tag == "select") {
        focusOn(0);
        repaint();
        Interaction result { FormEffect::OpenSelect };
        result.select = &control;
        return result;
    }
    if (tag == "button") {
        std::string type = lower(attribute(control, "type"));
        const dom::Element* form = m_forms->formOwner(control);
        if (type == "reset" && form) {
            for (const dom::Element* c : m_forms->controls(form))
                m_forms->reset(*c);
            repaint();
            return { FormEffect::Changed };
        }
        if ((type.empty() || type == "submit") && form) {
            Interaction result { FormEffect::Submit };
            result.request = submitWithEvent(*form, &control);
            std::string target = lower(control.hasAttribute("formtarget") ? attribute(control, "formtarget") : attribute(*form, "target"));
            result.newTab = target == "_blank";
            return result.request ? result : Interaction {};
        }
    }
    return {};
}

void Page::blur()
{
    if (m_forms && m_forms->focused) {
        m_forms->focused = nullptr;
        repaint();
    }
}

Page::Interaction Page::typeText(std::string_view text)
{
    if (!m_forms || !m_forms->focused || !takesText(*m_forms->focused))
        return {};
    const dom::Element& control = *m_forms->focused;
    auto& s = m_forms->state(control);
    std::string clean;
    for (char c : text) {
        if (tagOf(control) == "textarea" || (c != '\n' && c != '\r'))
            clean += c;
    }
    // maxlength counts characters
    if (const std::string* max = control.getAttribute("maxlength")) {
        int limit = -1;
        std::from_chars(max->data(), max->data() + max->size(), limit);
        if (limit >= 0) {
            auto characters = [](std::string_view v) { return std::count_if(v.begin(), v.end(), [](char c) { return (static_cast<unsigned char>(c) & 0xC0) != 0x80; }); };
            while (!clean.empty() && characters(s.value) + characters(clean) > limit) {
                clean.pop_back();
                while (!clean.empty() && (static_cast<unsigned char>(clean.back()) & 0xC0) == 0x80)
                    clean.pop_back();
            }
        }
    }
    s.value.insert(std::min(m_forms->caret, s.value.size()), clean);
    m_forms->caret += clean.size();
    repaint();
    dispatchEvent(&control, "input");
    return { FormEffect::Changed };
}

Page::Interaction Page::editKey(EditKey key)
{
    if (!m_forms || !m_forms->focused)
        return {};
    const dom::Element& control = *m_forms->focused;
    const std::string& tag = tagOf(control);

    if (tag == "select") {
        auto options = m_forms->optionsOf(control);
        auto& s = m_forms->state(control);
        if ((key == EditKey::Up || key == EditKey::Down) && !options.empty()) {
            s.selected = std::clamp(s.selected + (key == EditKey::Down ? 1 : -1), 0, static_cast<int>(options.size()) - 1);
            repaint();
            return { FormEffect::Changed };
        }
        if (key == EditKey::Enter || key == EditKey::Space) {
            Interaction result { FormEffect::OpenSelect };
            result.select = &control;
            return result;
        }
        return {};
    }
    if (!takesText(control)) {
        // checkboxes, radios, buttons: Space or Enter activates them
        if (key == EditKey::Space || (key == EditKey::Enter && (isSubmitButton(control) || tag == "button")))
            return activate(control);
        return {};
    }

    auto& s = m_forms->state(control);
    size_t& caret = m_forms->caret;
    caret = std::min(caret, s.value.size());
    switch (key) {
    case EditKey::Backspace:
        if (caret > 0) {
            size_t start = previousCharacter(s.value, caret);
            s.value.erase(start, caret - start);
            caret = start;
        }
        break;
    case EditKey::Delete:
        if (caret < s.value.size())
            s.value.erase(caret, nextCharacter(s.value, caret) - caret);
        break;
    case EditKey::Left: caret = previousCharacter(s.value, caret); break;
    case EditKey::Right: caret = nextCharacter(s.value, caret); break;
    case EditKey::Home: caret = 0; break;
    case EditKey::End: caret = s.value.size(); break;
    case EditKey::Space: return typeText(" ");
    case EditKey::Enter: {
        if (tag == "textarea")
            return typeText("\n");
        // "Implicit submission": Enter submits the field's form, as if its
        // first submit button was pressed.
        const dom::Element* form = m_forms->formOwner(control);
        if (!form)
            return {};
        const dom::Element* submitter = nullptr;
        size_t textFields = 0;
        for (const dom::Element* c : m_forms->controls(form)) {
            if (!submitter && isSubmitButton(*c) && !isDisabled(*c))
                submitter = c;
            textFields += takesText(*c) && tagOf(*c) == "input";
        }
        if (submitter)
            return activate(*submitter);
        if (textFields > 1)
            return {}; // no button and several fields: the standard says no
        Interaction result { FormEffect::Submit };
        result.request = submitWithEvent(*form, nullptr);
        result.newTab = lower(attribute(*form, "target")) == "_blank";
        return result.request ? result : Interaction {};
    }
    default:
        return {};
    }
    repaint();
    return { FormEffect::Changed };
}

bool Page::focusNextControl(bool forward)
{
    if (!m_forms)
        return false;
    std::vector<const dom::Element*> focusable;
    for (const dom::Element* c : m_forms->controls()) {
        if (!isDisabled(*c) && !(tagOf(*c) == "input" && inputType(*c) == "hidden") && elementRect(*c))
            focusable.push_back(c);
    }
    if (focusable.empty())
        return false;
    auto it = std::find(focusable.begin(), focusable.end(), m_forms->focused);
    size_t index;
    if (it == focusable.end())
        index = forward ? 0 : focusable.size() - 1;
    else if (forward)
        index = (static_cast<size_t>(it - focusable.begin()) + 1) % focusable.size();
    else
        index = (static_cast<size_t>(it - focusable.begin()) + focusable.size() - 1) % focusable.size();
    const dom::Element* next = focusable[index];
    m_forms->focused = next;
    m_forms->caret = takesText(*next) ? m_forms->state(*next).value.size() : 0;
    repaint();
    return true;
}

std::vector<std::string> Page::selectOptions(const dom::Element& select) const
{
    std::vector<std::string> labels;
    if (m_forms) {
        for (const dom::Element* option : m_forms->optionsOf(select))
            labels.push_back(optionLabel(*option));
    }
    return labels;
}

int Page::selectedIndex(const dom::Element& select) const { return m_forms ? m_forms->state(select).selected : -1; }

void Page::chooseOption(const dom::Element& select, int index)
{
    if (!m_forms)
        return;
    int count = static_cast<int>(m_forms->optionsOf(select).size());
    if (index >= 0 && index < count) {
        m_forms->state(select).selected = index;
        repaint();
    }
}

// Scripts see a submit event first and can cancel it (preventDefault).
std::optional<net::Request> Page::submitWithEvent(const dom::Element& form, const dom::Element* submitter)
{
    if (!dispatchEvent(&form, "submit"))
        return std::nullopt;
    return submitForm(form, submitter);
}

std::optional<net::Request> Page::submitForm(const dom::Element& form, const dom::Element* submitter) const
{
    if (!m_forms)
        return std::nullopt;
    auto formAttribute = [&](std::string_view submitterName, std::string_view formName) {
        if (submitter && submitter->hasAttribute(submitterName))
            return attribute(*submitter, submitterName);
        return attribute(form, formName);
    };

    // The entry list (HTML: "constructing the entry list").
    std::vector<std::pair<std::string, std::string>> entries;
    for (const dom::Element* c : m_forms->controls(&form)) {
        if (isDisabled(*c))
            continue;
        std::string name = attribute(*c, "name");
        const std::string& tag = tagOf(*c);
        if (tag == "button" || isSubmitButton(*c) || (tag == "input" && (inputType(*c) == "reset" || inputType(*c) == "button"))) {
            if (c == submitter && !name.empty()) {
                if (tag == "input" && inputType(*c) == "image") {
                    entries.emplace_back(name + ".x", "0");
                    entries.emplace_back(name + ".y", "0");
                } else {
                    entries.emplace_back(name, attribute(*c, "value"));
                }
            }
            continue;
        }
        if (name.empty())
            continue;
        if (tag == "select") {
            auto options = m_forms->optionsOf(*c);
            int selected = m_forms->state(*c).selected;
            if (selected >= 0 && selected < static_cast<int>(options.size()))
                entries.emplace_back(name, optionValue(*options[static_cast<size_t>(selected)]));
        } else if (tag == "textarea") {
            std::string value;
            for (char ch : m_forms->state(*c).value) // newlines are sent as CRLF
                value += ch == '\n' ? std::string("\r\n") : std::string(1, ch);
            entries.emplace_back(name, value);
        } else {
            std::string type = inputType(*c);
            if (type == "checkbox" || type == "radio") {
                if (m_forms->state(*c).checked)
                    entries.emplace_back(name, c->hasAttribute("value") ? attribute(*c, "value") : "on");
            } else if (type == "file") {
                entries.emplace_back(name, ""); // no file picking yet
            } else {
                entries.emplace_back(name, m_forms->state(*c).value);
            }
        }
    }

    std::string actionText = formAttribute("formaction", "action");
    auto action = actionText.empty() ? std::optional<net::URL>(m_response.url) : net::URL::parse(actionText, &m_response.url);
    if (!action || (action->scheme() != "http" && action->scheme() != "https" && action->scheme() != "file"))
        return std::nullopt; // javascript: and friends aren't supported
    std::string method = lower(formAttribute("formmethod", "method"));
    std::string enctype = lower(formAttribute("formenctype", "enctype"));

    std::string encoded;
    for (const auto& [name, value] : entries)
        encoded += (encoded.empty() ? "" : "&") + formEncode(name) + "=" + formEncode(value);

    net::Request request;
    std::string referer = m_response.url.serialize(false);
    if (method == "post") {
        request.url = *action;
        request.method = "POST";
        if (enctype == "multipart/form-data") {
            std::string boundary = "----VireoFormBoundary" + std::to_string(std::hash<std::string>{}(encoded) & 0xFFFFFFFF);
            for (const auto& [name, value] : entries) {
                std::string safeName;
                for (char ch : name)
                    safeName += ch == '"' ? std::string("%22") : std::string(1, ch);
                request.body += "--" + boundary + "\r\nContent-Disposition: form-data; name=\"" + safeName + "\"\r\n\r\n" + value + "\r\n";
            }
            request.body += "--" + boundary + "--\r\n";
            request.headers.add("Content-Type", "multipart/form-data; boundary=" + boundary);
        } else {
            request.body = encoded;
            request.headers.add("Content-Type", "application/x-www-form-urlencoded");
        }
        std::string origin = m_response.url.scheme() + "://" + m_response.url.hostAndPort();
        request.headers.add("Origin", origin);
    } else {
        // GET: the entries replace the action URL's query.
        std::string base = action->scheme() + "://" + action->hostAndPort() + action->path();
        auto url = net::URL::parse(base + "?" + encoded);
        if (!url)
            return std::nullopt;
        request.url = *url;
    }
    request.headers.add("Referer", referer);
    return request;
}

std::optional<float> Page::cssAnchorPosition(std::string_view fragment) const
{
    if (!m_layout || fragment.empty())
        return std::nullopt;
    if (fragment == "top")
        return 0.f;
    return findAnchor(*m_layout, fragment);
}

std::expected<std::unique_ptr<Page>, std::string>
Page::load(const net::URL& url, layout::FontProvider& fonts, const layout::Viewport& viewport,
           const net::LoadOptions& options, Subresources subresources)
{
    net::Request request;
    request.url = url;
    return load(request, fonts, viewport, options, subresources);
}

std::expected<std::unique_ptr<Page>, std::string>
Page::load(const net::Request& request, layout::FontProvider& fonts, const layout::Viewport& viewport,
           const net::LoadOptions& options, Subresources subresources)
{
    auto start = Clock::now();
    auto response = net::load(request, options);
    if (!response)
        return std::unexpected(response.error());
    double loadMs = millisecondsSince(start);
    auto page = fromResponse(std::move(*response), fonts, viewport, subresources, options);
    page->m_timings.load = loadMs;
    return page;
}

std::unique_ptr<Page> Page::fromResponse(net::Response response, layout::FontProvider& fonts,
                                         const layout::Viewport& viewport, Subresources subresources,
                                         const net::LoadOptions& options)
{
    std::unique_ptr<Page> page(new Page(fonts, viewport));
    page->m_response = std::move(response);
    page->build(subresources, options);
    return page;
}

void Page::build(Subresources subresources, const net::LoadOptions& options)
{
    std::string mime = m_response.mimeType();
    m_encoding = text::detectHtmlEncoding(m_response.body, m_response.charset());
    std::string decoded = text::decodeToUtf8(m_response.body, m_encoding);

    if (mime.empty() || mime == "text/html" || mime == "application/xhtml+xml") {
        m_source = std::move(decoded);
    } else if (mime == "image/png" || mime == "image/jpeg" || mime == "image/gif" || mime == "image/webp" || mime == "image/svg+xml") {
        // An image on its own: shown centered on a dark background.
        std::string name = m_response.url.path();
        name = name.substr(name.rfind('/') + 1);
        m_source = "<!doctype html><title>" + escapeHtml(net::percentDecode(name)) + "</title>"
            "<body style='margin:0;background:#1e1e1e;display:flex;justify-content:center;align-items:center;min-height:100vh'>"
            "<img style='max-width:100%' src=\"" + escapeHtml(m_response.url.serialize()) + "\">";
        m_imageDocument = true;
    } else if (mime.starts_with("text/") || mime.ends_with("json") || mime.ends_with("javascript") || mime.ends_with("xml")) {
        m_source = "<pre style='white-space: pre-wrap; font-family: monospace'>" + escapeHtml(decoded) + "</pre>";
    } else {
        m_source = "<p>Vireo can't display <b>" + escapeHtml(mime) + "</b> content yet.</p>";
    }

    auto start = Clock::now();
    m_document = html::Parser(m_source).parse();
    m_timings.parse = millisecondsSince(start);

    if (const dom::Element* title = findElement(*m_document, "title"))
        m_title = collapseWhitespace(textContent(*title));

    start = Clock::now();
    m_resolver = std::make_unique<css::StyleResolver>();

    // No <!DOCTYPE html>: browsers use "quirks mode", where (among other
    // old behaviors) tables don't inherit text alignment and fonts.
    bool standards = false;
    for (const auto& child : m_document->children()) {
        if (child->type() == dom::NodeType::DocumentType)
            standards = static_cast<const dom::DocumentType&>(*child).name() == "html";
    }
    m_quirksMode = !standards;
    if (m_quirksMode) {
        m_resolver->addStylesheet(css::parseStylesheet(
                                      "table { white-space: normal; line-height: normal; font-weight: normal; font-size: medium;"
                                      " font-variant: normal; font-style: normal; text-align: start }"),
                                  css::Origin::UserAgent);
    }
    loadStylesheets(subresources != Subresources::None, options);
    m_timings.stylesheets = millisecondsSince(start);

    m_images = std::make_unique<PageImages>(m_response.url);
    m_forms = std::make_unique<PageForms>(*m_document);
    m_cookieJar = options.cookies;
    m_fetchOptions.cookies = options.cookies;
    m_fetchOptions.cache = options.cache;
    if (scriptingEnabled() && !m_imageDocument) {
        start = Clock::now();
        runScripts(subresources != Subresources::None, options);
        refreshStylesheets(); // what scripts added
        m_timings.scripts = millisecondsSince(start);
    }

    start = Clock::now();
    m_styled = m_resolver->resolve(*m_document);
    m_styledVersion = m_document->version;
    m_timings.style = millisecondsSince(start);

    if (subresources != Subresources::None && !m_fontFaces.empty()) {
        start = Clock::now();
        loadFonts(options);
        m_timings.fonts = millisecondsSince(start);
    }

    start = Clock::now();
    collectImages();
    if (m_imageDocument) {
        // The image is the response itself: no need to fetch it again.
        std::string url = m_response.url.serialize(false);
        ImageMap own;
        if (auto image = gfx::decodeImage(m_response.body))
            own[url] = std::make_shared<const gfx::Image>(std::move(*image));
        else if (svg::looksLikeSvg(m_response.body))
            own[url] = svg::decodeSvgImage(m_response.body);
        if (own[url])
            installImages(std::move(own));
    }
    if (subresources == Subresources::All)
        installImages(fetchImages(m_pendingImageUrls, options));
    m_timings.images = millisecondsSince(start);

    relayout();
    m_retiredResolvers.clear();
    m_renderedVersion = m_document->version;
}

std::shared_ptr<const css::Stylesheet> Page::parseSheet(const std::string& css, const net::URL* base)
{
    auto sheet = css::parseStylesheet(css);
    if (base) {
        // url(...) in a stylesheet is relative to the stylesheet, not the page.
        css::rewriteUrls(sheet, [&](std::string_view raw) {
            auto absolute = net::URL::parse(raw, base);
            return absolute ? absolute->serialize() : std::string(raw);
        });
    }
    m_fontFaces.insert(m_fontFaces.end(), sheet.fontFaces.begin(), sheet.fontFaces.end());
    return std::make_shared<const css::Stylesheet>(std::move(sheet));
}

namespace {
std::string sheetKey(const SheetSource& source)
{
    return source.url ? "url " + source.url->serialize() : "css " + source.text;
}
} // namespace

void Page::loadStylesheets(bool fetch, const net::LoadOptions& options)
{
    m_loadSubresources = fetch;
    std::vector<SheetSource> sources;
    gatherStylesheets(*m_document, m_response.url, sources);

    std::vector<net::URL> urls;
    for (const auto& source : sources) {
        if (source.url && fetch)
            urls.push_back(*source.url);
    }
    auto responses = net::loadAll(urls, options); // all at once, in parallel

    size_t next = 0;
    for (const auto& source : sources) {
        std::string key = sheetKey(source);
        if (source.element && source.url)
            m_linksDone.insert(source.element);
        if (!source.url) {
            if (!m_sheetCache.contains(key))
                m_sheetCache[key] = parseSheet(source.text, nullptr);
        } else if (fetch) {
            auto& css = responses[next++];
            if (!css || css->status >= 400) {
                std::cerr << "vireo: stylesheet " << source.url->serialize() << ": " << (css ? css->reason : css.error()) << "\n";
                m_sheetsFailed.insert(key);
                continue;
            }
            std::string encoding = text::normalizeEncodingLabel(css->charset());
            m_sheetCache[key] = parseSheet(text::decodeToUtf8(css->body, encoding.empty() ? "utf-8" : encoding), &css->url);
        } else {
            continue;
        }
        m_sheetKeys.push_back(key);
        m_resolver->addStylesheet(m_sheetCache[key]);
    }
}

bool Page::refreshStylesheets(bool fireEvents)
{
    if (!m_document || !m_resolver)
        return false;
    std::vector<SheetSource> sources;
    gatherStylesheets(*m_document, m_response.url, sources);
    std::vector<std::string> keys;
    std::vector<std::pair<const dom::Element*, bool>> events; // link, loaded
    for (const auto& source : sources) {
        std::string key = sheetKey(source);
        if (!source.url) {
            if (!m_sheetCache.contains(key))
                m_sheetCache[key] = parseSheet(source.text, nullptr);
            keys.push_back(key);
            continue;
        }
        if (m_sheetCache.contains(key)) {
            keys.push_back(key);
            if (fireEvents && source.element && m_linksDone.insert(source.element).second)
                events.push_back({ source.element, true });
        } else if (m_sheetsFailed.contains(key) || !m_loadSubresources) {
            if (fireEvents && source.element && m_linksDone.insert(source.element).second)
                events.push_back({ source.element, false });
        } else if (m_sheetsLoading.insert(key).second) {
            // Downloads in the background; the page restyles when it's here.
            net::URL url = *source.url;
            net::LoadOptions options = m_fetchOptions;
            ++m_fetchRunning;
            m_fetchThreads.emplace_back([this, url, key, options](std::stop_token stop) mutable {
                options.stop = stop;
                auto css = net::load(url, options);
                if (!css || css->status >= 400) {
                    finishBackground({ 0, key, FetchResult::Kind::Stylesheet, true });
                    return;
                }
                std::string encoding = text::normalizeEncodingLabel(css->charset());
                // key, then the text: "key\0css" (the URL is in the key)
                finishBackground({ 0, key + '\0' + text::decodeToUtf8(css->body, encoding.empty() ? "utf-8" : encoding), FetchResult::Kind::Stylesheet });
            });
        }
    }
    bool changed = keys != m_sheetKeys;
    if (changed) {
        // A new resolver over the cached sheets; the old one lives until the
        // page is restyled (styled nodes point into its sheets).
        auto resolver = std::make_unique<css::StyleResolver>();
        if (m_quirksMode) {
            resolver->addStylesheet(css::parseStylesheet(
                                        "table { white-space: normal; line-height: normal; font-weight: normal; font-size: medium;"
                                        " font-variant: normal; font-style: normal; text-align: start }"),
                                    css::Origin::UserAgent);
        }
        for (const auto& key : keys)
            resolver->addStylesheet(m_sheetCache[key]);
        m_retiredResolvers.push_back(std::move(m_resolver));
        m_resolver = std::move(resolver);
        m_sheetKeys = std::move(keys);
        ++m_document->version;
    }
    for (const auto& [link, loaded] : events)
        m_bindings->dispatch(link, loaded ? "load" : "error", false);
    return changed;
}

// Downloads the @font-face fonts the page's text uses and hands them to
// the font provider, before the first layout.
void Page::loadFonts(const net::LoadOptions& options)
{
    // Families named in some element's font-family.
    std::unordered_set<std::string> used;
    auto lower = [](std::string_view s) {
        std::string out;
        for (char c : s) {
            if (c != '"' && c != '\'')
                out += static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
        }
        size_t start = out.find_first_not_of(' '), end = out.find_last_not_of(' ');
        return start == std::string::npos ? std::string() : out.substr(start, end - start + 1);
    };
    std::unordered_set<std::string> seenValues;
    auto walk = [&](auto& self, const css::StyledNode& node) -> void {
        if (const std::string* families = node.style.get("font-family"); families && seenValues.insert(*families).second) {
            std::string_view rest = *families;
            while (!rest.empty()) {
                size_t comma = rest.find(',');
                used.insert(lower(rest.substr(0, comma)));
                rest = comma == std::string_view::npos ? std::string_view {} : rest.substr(comma + 1);
            }
        }
        for (const auto& child : node.children)
            self(self, *child);
    };
    if (m_styled)
        walk(walk, *m_styled);

    constexpr size_t kMaxFonts = 24;
    std::vector<const css::FontFace*> faces;
    std::vector<net::URL> urls;
    std::unordered_set<std::string> seenUrls;
    for (const css::FontFace& face : m_fontFaces) {
        if (faces.size() >= kMaxFonts || !face.coversLatin || !used.contains(lower(face.family)))
            continue;
        auto url = net::URL::parse(face.sources.front(), &m_response.url);
        if (!url || !seenUrls.insert(url->serialize()).second)
            continue;
        faces.push_back(&face);
        urls.push_back(*url);
    }
    auto responses = net::loadAll(urls, options);
    for (size_t i = 0; i < faces.size(); ++i) {
        if (options.stop.stop_requested() || !responses[i] || responses[i]->status >= 400)
            continue;
        const css::FontFace& face = *faces[i];
        if (m_fonts.addWebFont(face.family, face.minWeight, face.maxWeight, face.italic, std::move(responses[i]->body)))
            ++m_timings.fontCount;
        else
            std::cerr << "vireo: font " << urls[i].serialize() << ": not a font Vireo can read\n";
    }
}

void Page::collectImages()
{
    constexpr size_t kMaxImages = 300;
    std::vector<std::string> urls;
    std::unordered_set<std::string> seen;
    auto want = [&](const std::string& url) {
        if (urls.size() < kMaxImages && seen.insert(url).second)
            urls.push_back(url);
    };

    // Only rendered elements: display:none subtrees aren't in the styled tree.
    auto walk = [&](auto& self, const css::StyledNode& node) -> void {
        if (node.node->isElement()) {
            const auto& element = static_cast<const dom::Element&>(*node.node);
            if (element.tagName() == "img") {
                if (auto src = imageSource(element)) {
                    if (auto url = net::URL::parse(*src, &m_response.url)) {
                        m_images->m_elements[&element] = url->serialize(false);
                        want(url->serialize(false));
                    }
                }
            }
            if (const std::string* background = node.style.get("background-image")) {
                if (auto url = m_images->resolveCss(*background))
                    want(*url);
            }
        }
        for (const auto& child : node.children)
            self(self, *child);
    };
    if (m_styled)
        walk(walk, *m_styled);
    m_pendingImageUrls = std::move(urls);
}

Page::ImageMap Page::fetchImages(const std::vector<std::string>& urls, const net::LoadOptions& options)
{
    std::vector<net::URL> parsed;
    for (const auto& url : urls)
        parsed.push_back(*net::URL::parse(url));
    auto responses = net::loadAll(parsed, options);

    std::vector<std::shared_ptr<const gfx::Image>> decoded(responses.size());
    parallelFor(responses.size(), [&](size_t i) {
        if (options.stop.stop_requested() || !responses[i] || responses[i]->status >= 400)
            return;
        const std::string& body = responses[i]->body;
        if (auto image = gfx::decodeImage(body))
            decoded[i] = std::make_shared<const gfx::Image>(std::move(*image));
        else if (svg::looksLikeSvg(body))
            decoded[i] = svg::decodeSvgImage(body);
    });

    ImageMap images;
    for (size_t i = 0; i < urls.size(); ++i) {
        if (decoded[i])
            images[urls[i]] = std::move(decoded[i]);
    }
    return images;
}

void Page::installImages(ImageMap images)
{
    for (auto& [url, image] : images) {
        if (m_images->m_images.emplace(url, std::move(image)).second)
            ++m_timings.imageCount;
    }
    m_pendingImageUrls.clear();
}

void Page::addImages(ImageMap images)
{
    installImages(std::move(images));
    relayout();
}

void Page::relayout()
{
    if (!m_styled) {
        m_layout.reset();
        m_displayList = {};
        m_scaledList = {};
        return;
    }
    auto start = Clock::now();
    m_layout = layout::layoutDocument(*m_styled, m_viewport, m_fonts, m_images.get());
    m_timings.layout = millisecondsSince(start);

    start = Clock::now();
    m_displayList = paint::buildDisplayList(*m_layout, m_fonts, m_images.get(), m_forms.get());
    updateScaledList();
    m_timings.paint = millisecondsSince(start);
}

void Page::setViewport(const layout::Viewport& viewport)
{
    layout::Viewport scaled = viewport;
    scaled.width = viewport.width / m_zoom;
    scaled.height = viewport.height / m_zoom;
    m_windowViewport = viewport;
    if (scaled.width == m_viewport.width && scaled.height == m_viewport.height)
        return;
    m_viewport = scaled;
    relayout();
}

void Page::setZoom(float zoom, float deviceScale, const layout::Viewport& window)
{
    m_zoom = std::clamp(zoom, 0.25f, 5.f);
    m_deviceScale = deviceScale;
    m_windowViewport = window;
    layout::Viewport scaled = window;
    scaled.width = window.width / m_zoom;
    scaled.height = window.height / m_zoom;
    if (scaled.width != m_viewport.width || scaled.height != m_viewport.height || !m_layout) {
        m_viewport = scaled;
        relayout();
    } else {
        updateScaledList();
    }
}

void Page::updateScaledList()
{
    float factor = m_zoom * m_deviceScale;
    m_scaledList = factor == 1 ? paint::DisplayList {} : paint::scaleDisplayList(m_displayList, factor);
}

std::vector<Page::TextMatch> Page::findText(std::string_view query) const
{
    std::vector<TextMatch> matches;
    if (query.empty())
        return matches;
    auto lower = [](std::string_view s) {
        std::string out(s);
        for (char& c : out)
            c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
        return out;
    };
    std::string needle = lower(query);
    for (const auto& item : m_displayList.items) {
        if (item.kind != paint::DisplayItem::Kind::Text || !item.font)
            continue;
        std::string haystack = lower(item.text);
        for (size_t pos = haystack.find(needle); pos != std::string::npos; pos = haystack.find(needle, pos + needle.size())) {
            float x = item.x + item.font->measure(std::string_view(item.text).substr(0, pos));
            float width = item.font->measure(std::string_view(item.text).substr(pos, needle.size()));
            float top = item.baseline - item.font->ascent();
            matches.push_back({ { x * m_zoom, top * m_zoom, width * m_zoom, (item.font->ascent() + item.font->descent()) * m_zoom }, item.fixed });
        }
    }
    std::stable_sort(matches.begin(), matches.end(), [](const TextMatch& a, const TextMatch& b) {
        if (std::abs(a.rect.y - b.rect.y) > 2)
            return a.rect.y < b.rect.y;
        return a.rect.x < b.rect.x;
    });
    return matches;
}

namespace {

bool isTextItem(const paint::DisplayItem& item) { return item.kind == paint::DisplayItem::Kind::Text && item.font && !item.text.empty(); }

bool isWordByte(char c)
{
    auto u = static_cast<unsigned char>(c);
    return u >= 0x80 || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '\'';
}

} // namespace

std::optional<Page::TextPosition> Page::textPositionAt(float x, float y, float scrollY) const
{
    x /= m_zoom;
    y /= m_zoom;
    scrollY /= m_zoom;
    // The nearest text: first by line (vertical distance), then horizontally.
    std::optional<TextPosition> best;
    float bestDy = 0, bestDx = 0;
    const auto& items = m_displayList.items;
    for (size_t i = 0; i < items.size(); ++i) {
        const auto& item = items[i];
        if (!isTextItem(item))
            continue;
        float py = item.fixed ? y - scrollY : y;
        float top = item.baseline - item.font->ascent(), bottom = item.baseline + item.font->descent();
        float dy = py < top ? top - py : py > bottom ? py - bottom : 0;
        float dx = x < item.x ? item.x - x : x > item.x + item.width ? x - item.x - item.width : 0;
        if (!best || dy < bestDy - 0.5f || (std::abs(dy - bestDy) <= 0.5f && dx < bestDx)) {
            best = TextPosition { i, item.font->offsetAt(item.text, x - item.x) };
            bestDy = dy;
            bestDx = dx;
        }
    }
    return best;
}

void Page::setSelection(TextPosition anchor, TextPosition focus) { m_selection = std::pair { anchor, focus }; }

std::optional<std::pair<Page::TextPosition, Page::TextPosition>> Page::orderedSelection() const
{
    if (!m_selection)
        return std::nullopt;
    auto [a, b] = *m_selection;
    if (b < a)
        std::swap(a, b);
    const auto& items = m_displayList.items;
    if (b.item >= items.size() || !isTextItem(items[a.item]) || !isTextItem(items[b.item]))
        return std::nullopt; // the page changed under it
    a.offset = std::min(a.offset, items[a.item].text.size());
    b.offset = std::min(b.offset, items[b.item].text.size());
    if (a == b)
        return std::nullopt;
    return std::pair { a, b };
}

bool Page::hasSelection() const { return orderedSelection().has_value(); }

bool Page::selectWordAt(float x, float y, float scrollY)
{
    auto at = textPositionAt(x, y, scrollY);
    if (!at)
        return false;
    const std::string& text = m_displayList.items[at->item].text;
    size_t start = std::min(at->offset, text.size()), end = start;
    if (end < text.size() && isWordByte(text[end])) {
        while (start > 0 && isWordByte(text[start - 1]))
            --start;
        while (end < text.size() && isWordByte(text[end]))
            ++end;
    } else if (end < text.size()) { // punctuation or a space: select that one character
        ++end;
        while (end < text.size() && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80)
            ++end;
    }
    setSelection({ at->item, start }, { at->item, end });
    return start != end;
}

void Page::selectAll()
{
    const auto& items = m_displayList.items;
    std::optional<size_t> first, last;
    for (size_t i = 0; i < items.size(); ++i) {
        if (isTextItem(items[i])) {
            if (!first)
                first = i;
            last = i;
        }
    }
    if (first)
        setSelection({ *first, 0 }, { *last, items[*last].text.size() });
}

std::string Page::selectedText() const
{
    auto range = orderedSelection();
    if (!range)
        return {};
    auto [a, b] = *range;
    const auto& items = m_displayList.items;
    std::string out;
    const paint::DisplayItem* previous = nullptr;
    for (size_t i = a.item; i <= b.item; ++i) {
        const auto& item = items[i];
        if (!isTextItem(item))
            continue;
        size_t from = i == a.item ? a.offset : 0, to = i == b.item ? b.offset : item.text.size();
        if (previous) {
            if (std::abs(item.baseline - previous->baseline) > 2 || item.fixed != previous->fixed)
                out += '\n';
            else if (item.x > previous->x + previous->width + 1 && !out.ends_with(' ') && item.text.front() != ' ')
                out += ' ';
        }
        out += item.text.substr(from, to - from);
        previous = &item;
    }
    return out;
}

std::vector<Page::TextMatch> Page::selectionRects() const
{
    std::vector<TextMatch> rects;
    auto range = orderedSelection();
    if (!range)
        return rects;
    auto [a, b] = *range;
    const auto& items = m_displayList.items;
    for (size_t i = a.item; i <= b.item; ++i) {
        const auto& item = items[i];
        if (!isTextItem(item))
            continue;
        size_t from = i == a.item ? a.offset : 0, to = i == b.item ? b.offset : item.text.size();
        float x0 = item.x + item.font->xAt(item.text, from), x1 = item.x + item.font->xAt(item.text, to);
        float top = item.baseline - item.font->ascent();
        if (x1 > x0)
            rects.push_back({ { x0 * m_zoom, top * m_zoom, (x1 - x0) * m_zoom, (item.font->ascent() + item.font->descent()) * m_zoom }, item.fixed });
    }
    return rects;
}

std::optional<net::URL> Page::linkAt(float x, float y, float scrollY) const
{
    x /= m_zoom;
    y /= m_zoom;
    scrollY /= m_zoom;
    if (!m_layout)
        return std::nullopt;
    for (const dom::Node* node = hitTest(*m_layout, x, y, scrollY); node; node = node->parent()) {
        if (!node->isElement())
            continue;
        const auto& element = static_cast<const dom::Element&>(*node);
        if (element.tagName() != "a" && element.tagName() != "area")
            continue;
        if (const std::string* href = element.getAttribute("href"))
            return net::URL::parse(*href, &m_response.url);
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// Scripts
// ---------------------------------------------------------------------------

namespace {
std::atomic<bool> g_scripting { true };
std::mutex g_storageMutex;
std::filesystem::path g_storageDirectory;

// The file holding a site's localStorage: one per origin.
std::filesystem::path storageFile(const net::URL& url)
{
    std::lock_guard lock(g_storageMutex);
    if (g_storageDirectory.empty())
        return {};
    std::string name;
    if (url.scheme() == "http" || url.scheme() == "https") {
        name = url.scheme() + "_" + url.hostAndPort();
        for (char& c : name) {
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_'))
                c = '_';
        }
    } else if (url.scheme() == "file") {
        name = "file";
    } else {
        return {}; // data:, about: have no lasting storage
    }
    return g_storageDirectory / (name + ".json");
}
} // namespace

namespace {
// The specifiers a module imports statically: `import x from "a"`,
// `import "a"`, `export * from "a"` (not import(), which may never run).
// A rough scan: a false hit only downloads something unused.
std::vector<std::string> staticImports(std::string_view source)
{
    std::vector<std::string> out;
    auto identifier = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '$' || c == '.'; };
    for (std::string_view keyword : { std::string_view("from"), std::string_view("import") }) {
        for (size_t at = source.find(keyword); at != std::string_view::npos && out.size() < 64; at = source.find(keyword, at + 1)) {
            if (at > 0 && identifier(source[at - 1]))
                continue;
            size_t i = at + keyword.size();
            while (i < source.size() && (source[i] == ' ' || source[i] == '\t' || source[i] == '\n' || source[i] == '\r'))
                ++i;
            if (i >= source.size() || (source[i] != '"' && source[i] != '\''))
                continue;
            size_t end = source.find(source[i], i + 1);
            if (end == std::string_view::npos || end - i > 300)
                continue;
            std::string_view specifier = source.substr(i + 1, end - i - 1);
            if (!specifier.empty() && specifier.find('\n') == std::string_view::npos)
                out.emplace_back(specifier);
        }
    }
    return out;
}
} // namespace

// Module sources by URL, shared with the threads that download them.
struct Page::ModuleCache {
    std::mutex mutex;
    std::unordered_map<std::string, std::string> sources;
    std::unordered_set<std::string> failed;
    std::function<std::optional<std::string>(const std::string&, const std::string&)> resolve;
    net::URL document;

    std::optional<std::string> get(const std::string& url)
    {
        std::lock_guard lock(mutex);
        auto it = sources.find(url);
        return it == sources.end() ? std::nullopt : std::optional(it->second);
    }
    void put(const std::string& url, std::string source)
    {
        std::lock_guard lock(mutex);
        sources[url] = std::move(source);
    }
    bool allowed(const net::URL& url) const { return url.scheme() != "file" || document.scheme() == "file"; }

    // Downloads the modules the roots import, and theirs, in parallel a
    // level at a time (roots already here are just scanned).
    void prefetch(std::vector<std::string> roots, const net::LoadOptions& options)
    {
        std::unordered_set<std::string> seen;
        std::vector<std::string> level = std::move(roots);
        for (int depth = 0; depth < 20 && !level.empty() && seen.size() < 300; ++depth) {
            std::vector<std::string> known, missing;
            std::vector<net::URL> urls;
            for (const auto& url : level) {
                if (!seen.insert(url).second)
                    continue;
                std::lock_guard lock(mutex);
                if (sources.contains(url)) {
                    known.push_back(url);
                } else if (!failed.contains(url)) {
                    auto parsed = net::URL::parse(url);
                    if (parsed && allowed(*parsed)) {
                        missing.push_back(url);
                        urls.push_back(*parsed);
                    }
                }
            }
            auto responses = net::loadAll(urls, options);
            for (size_t k = 0; k < missing.size(); ++k) {
                std::lock_guard lock(mutex);
                if (responses[k] && responses[k]->status < 400) {
                    sources[missing[k]] = std::move(responses[k]->body);
                    known.push_back(missing[k]);
                } else {
                    failed.insert(missing[k]);
                }
            }
            std::vector<std::string> next;
            for (const auto& url : known) {
                std::vector<std::string> specifiers;
                {
                    std::lock_guard lock(mutex);
                    specifiers = staticImports(sources[url]);
                }
                for (const auto& specifier : specifiers)
                    if (auto resolved = resolve(specifier, url); resolved && !seen.contains(*resolved))
                        next.push_back(*resolved);
            }
            level = std::move(next);
        }
    }
};

namespace {
std::string scriptType(const dom::Element& e)
{
    const std::string* type = e.getAttribute("type");
    std::string t = type ? *type : "";
    for (char& c : t)
        c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    return t;
}
bool isModuleScript(const dom::Element& e) { return scriptType(e) == "module"; }
// Classic scripts (unless marked nomodule: we run modules) and modules.
bool runnableScript(const dom::Element& e)
{
    std::string t = scriptType(e);
    if (t == "module")
        return true;
    if (e.hasAttribute("nomodule"))
        return false;
    return t.empty() || t == "text/javascript" || t == "application/javascript" || t == "text/ecmascript" || t == "application/x-javascript";
}
} // namespace

void Page::setStorageDirectory(std::filesystem::path directory)
{
    std::lock_guard lock(g_storageMutex);
    g_storageDirectory = std::move(directory);
}

void Page::setScriptingEnabled(bool enabled) { g_scripting = enabled; }
bool Page::scriptingEnabled() { return g_scripting; }

// What the DOM bindings ask the page.
class PageScriptHost final : public script::ScriptHost {
public:
    explicit PageScriptHost(Page& page) : m_page(page) {}

    const net::URL& documentUrl() const override { return m_page.m_response.url; }
    std::optional<layout::Rect> elementBox(const dom::Element& element) override
    {
        m_page.flushForScripts(true);
        return m_page.cssElementRect(element);
    }
    const css::ComputedStyle* computedStyle(const dom::Element& element) override
    {
        m_page.flushForScripts(false);
        const css::ComputedStyle* found = nullptr;
        auto walk = [&](auto& self, const css::StyledNode& n) -> void {
            if (found)
                return;
            if (n.node == &element) {
                found = &n.style;
                return;
            }
            for (const auto& c : n.children)
                self(self, *c);
        };
        if (m_page.m_styled)
            walk(walk, *m_page.m_styled);
        return found;
    }
    layout::Viewport viewportSize() const override { return m_page.m_viewport; }
    float scrollPosition() const override { return m_page.m_scrollY; }
    void scrollTo(float y) override { m_page.m_scrollRequest = std::max(0.f, y); }
    std::string controlValue(const dom::Element& e) override
    {
        if (!m_page.m_forms)
            return {};
        auto& state = m_page.m_forms->state(e);
        if (tagOf(e) == "select") {
            auto options = m_page.m_forms->optionsOf(e);
            return state.selected >= 0 && state.selected < static_cast<int>(options.size()) ? optionValue(*options[static_cast<size_t>(state.selected)]) : "";
        }
        std::string type = tagOf(e) == "input" ? inputType(e) : "";
        if (type == "checkbox" || type == "radio") {
            const std::string* v = e.getAttribute("value");
            return v ? *v : "on";
        }
        return state.value;
    }
    void setControlValue(const dom::Element& e, const std::string& value) override
    {
        if (!m_page.m_forms)
            return;
        auto& state = m_page.m_forms->state(e);
        if (tagOf(e) == "select") {
            auto options = m_page.m_forms->optionsOf(e);
            state.selected = -1;
            for (size_t i = 0; i < options.size(); ++i) {
                if (optionValue(*options[i]) == value) {
                    state.selected = static_cast<int>(i);
                    break;
                }
            }
            return;
        }
        state.value = value;
    }
    bool controlChecked(const dom::Element& e) override { return m_page.m_forms && m_page.m_forms->state(e).checked; }
    void setControlChecked(const dom::Element& e, bool checked) override
    {
        if (m_page.m_forms)
            m_page.m_forms->state(e).checked = checked;
    }
    std::string cookies() override { return m_page.m_cookieJar ? m_page.m_cookieJar->header(m_page.m_response.url) : ""; }
    void setCookie(const std::string& cookie) override
    {
        if (m_page.m_cookieJar)
            m_page.m_cookieJar->store(m_page.m_response.url, cookie);
    }
    void fetch(double id, const script::FetchRequest& request) override { m_page.startFetch(id, request); }
    std::string loadStorage() override
    {
        std::filesystem::path file = storageFile(m_page.m_response.url);
        if (file.empty())
            return {};
        std::ifstream in(file, std::ios::binary);
        std::stringstream text;
        text << in.rdbuf();
        return text.str();
    }
    void scriptInserted(dom::Element& script) override { m_page.scriptInserted(script); }
    void saveStorage(const std::string& json) override
    {
        std::filesystem::path file = storageFile(m_page.m_response.url);
        if (file.empty() || json.size() > 5 * 1024 * 1024) // 5 MB a site, like other browsers
            return;
        std::error_code error;
        std::filesystem::create_directories(file.parent_path(), error);
        std::filesystem::path temp = file.string() + ".tmp";
        {
            std::ofstream out(temp, std::ios::binary | std::ios::trunc);
            out << json;
            if (!out)
                return;
        }
        std::filesystem::rename(temp, file, error);
    }
    void navigate(const net::URL& url, bool) override
    {
        net::Request request;
        request.url = url;
        m_page.m_navigation = request;
    }

private:
    Page& m_page;
};

void Page::flushForScripts(bool needLayout)
{
    if (!m_resolver)
        return;
    if (!m_styled || m_styledVersion != m_document->version) {
        m_layout.reset();
        if (m_bindings)
            refreshStylesheets(false); // <style> the script just added counts
        m_styled = m_resolver->resolve(*m_document);
        m_styledVersion = m_document->version;
    }
    if (needLayout && !m_layout && m_styled)
        m_layout = layout::layoutDocument(*m_styled, m_viewport, m_fonts, m_images.get());
}

void Page::runScripts(bool fetch, const net::LoadOptions& options)
{
    // Scripts we can run: classic JavaScript (not modules, not templates).
    auto isModule = isModuleScript;
    auto runnable = runnableScript;
    auto collect = [&](std::vector<const dom::Element*>& out) {
        auto walk = [&](auto& self, const dom::Node& n) -> void {
            for (const auto& c : n.children()) {
                if (c->isElement()) {
                    const auto& e = static_cast<const dom::Element&>(*c);
                    if (e.tagName() == "script" && runnable(e))
                        out.push_back(&e);
                    else if (e.tagName() == "template")
                        continue;
                }
                self(self, *c);
            }
        };
        walk(walk, *m_document);
    };
    // With scripting on, <noscript> is for browsers without it: browsers
    // read its contents as plain text, never shown, so drop them.
    {
        std::vector<dom::Element*> noscripts;
        auto findNoscript = [&](auto& self, dom::Node& n) -> void {
            for (const auto& c : n.children()) {
                if (c->isElement() && static_cast<dom::Element&>(*c).tagName() == "noscript")
                    noscripts.push_back(static_cast<dom::Element*>(c.get()));
                else
                    self(self, *c);
            }
        };
        findNoscript(findNoscript, *m_document);
        for (dom::Element* e : noscripts) {
            while (!e->children().empty())
                e->removeChild(e->children().back().get());
        }
    }
    std::vector<const dom::Element*> scripts;
    collect(scripts);

    m_engine = std::make_unique<script::Engine>();
    m_engine->console = [](std::string_view level, std::string_view text) {
        if (level == "error" || level == "warn")
            std::cerr << "[" << level << "] " << text << "\n";
    };
    m_scriptHost = std::make_unique<PageScriptHost>(*this);
    m_bindings = std::make_unique<script::DomBindings>(*m_engine, *m_document, *m_scriptHost);

    // Modules: an import map (<script type="importmap">) names bare
    // specifiers; everything else resolves like a URL.
    std::vector<std::pair<std::string, std::string>> importMap;
    {
        auto findMap = [&](auto& self, const dom::Node& n) -> const dom::Element* {
            for (const auto& c : n.children()) {
                if (c->isElement() && static_cast<const dom::Element&>(*c).tagName() == "script" && scriptType(static_cast<const dom::Element&>(*c)) == "importmap")
                    return static_cast<const dom::Element*>(c.get());
                if (const dom::Element* found = self(self, *c))
                    return found;
            }
            return nullptr;
        };
        if (const dom::Element* map = findMap(findMap, *m_document))
            importMap = m_engine->jsonStrings(textContent(*map), "imports");
    }
    net::URL documentUrl = m_response.url;
    m_engine->resolveModule = [importMap, documentUrl](const std::string& specifier, const std::string& base) -> std::optional<std::string> {
        bool relative = specifier.starts_with("/") || specifier.starts_with("./") || specifier.starts_with("../");
        if (!relative) {
            // Exact entries, then the longest "prefix/" entry.
            std::optional<std::pair<std::string, std::string>> best;
            for (const auto& [from, to] : importMap) {
                if (from == specifier)
                    return net::URL::parse(to, &documentUrl) ? std::optional(net::URL::parse(to, &documentUrl)->serialize()) : std::nullopt;
                if (from.ends_with('/') && specifier.starts_with(from) && (!best || from.size() > best->first.size()))
                    best = std::pair { from, to };
            }
            if (best) {
                auto url = net::URL::parse(best->second + specifier.substr(best->first.size()), &documentUrl);
                return url ? std::optional(url->serialize()) : std::nullopt;
            }
            if (specifier.find(':') == std::string::npos)
                return std::nullopt; // a bare name the page didn't map
        }
        auto baseUrl = net::URL::parse(base, &documentUrl);
        auto url = net::URL::parse(specifier, baseUrl ? &*baseUrl : &documentUrl);
        return url ? std::optional(url->serialize()) : std::nullopt;
    };
    m_modules = std::make_shared<ModuleCache>();
    auto modules = m_modules;
    modules->resolve = m_engine->resolveModule;
    modules->document = documentUrl;
    net::LoadOptions moduleOptions = m_fetchOptions;
    moduleOptions.timeout = std::chrono::milliseconds(10000);
    // Usually already prefetched; otherwise downloaded right here.
    m_engine->loadModule = [modules, moduleOptions](const std::string& url) -> std::optional<std::string> {
        if (auto source = modules->get(url))
            return source;
        auto parsed = net::URL::parse(url);
        if (!parsed || !modules->allowed(*parsed))
            return std::nullopt;
        auto response = net::load(*parsed, moduleOptions);
        if (!response || response->status >= 400)
            return std::nullopt;
        modules->put(url, response->body);
        return response->body;
    };
    // import(): download the module and what it imports in the background.
    m_engine->startImport = [this, modules, moduleOptions](const std::string& url, double id) {
        ++m_fetchRunning;
        m_fetchThreads.emplace_back([this, modules, moduleOptions, url, id](std::stop_token stop) mutable {
            moduleOptions.stop = stop;
            modules->prefetch({ url }, moduleOptions);
            finishBackground({ id, {}, FetchResult::Kind::Import });
        });
    };

    // Run scripts in document order; scripts that scripts add run after.
    auto& ran = m_bindings->startedScripts;
    constexpr size_t kMaxScripts = 200;
    for (int round = 0; round < 5 && !scripts.empty(); ++round) {
        std::vector<net::URL> urls;
        std::vector<size_t> external;
        for (size_t i = 0; i < scripts.size(); ++i) {
            const std::string* src = scripts[i]->getAttribute("src");
            if (src && fetch) {
                if (auto url = net::URL::parse(*src, &m_response.url)) {
                    urls.push_back(*url);
                    external.push_back(i);
                }
            }
        }
        auto responses = net::loadAll(urls, options);
        std::unordered_map<size_t, std::string> sources;
        for (size_t k = 0; k < external.size(); ++k) {
            if (responses[k] && responses[k]->status < 400)
                sources[external[k]] = std::move(responses[k]->body);
            else
                std::cerr << "[error] script " << urls[k].serialize() << ": " << (responses[k] ? responses[k]->reason : responses[k].error()) << "\n";
        }
        std::vector<size_t> order;
        for (size_t i = 0; i < scripts.size(); ++i)
            if (!isModule(*scripts[i]))
                order.push_back(i);
        for (size_t i = 0; i < scripts.size(); ++i)
            if (isModule(*scripts[i]))
                order.push_back(i);
        for (size_t i : order) {
            if (options.stop.stop_requested() || ran.size() >= kMaxScripts)
                break;
            const dom::Element* script = scripts[i];
            ran.insert(script);
            std::string name, source;
            if (script->getAttribute("src")) {
                auto it = sources.find(i);
                if (it == sources.end())
                    continue;
                source = std::move(it->second);
                name = *script->getAttribute("src");
            } else {
                source = textContent(*script);
                name = "inline script";
            }
            m_engine->beginTask();
            if (isModule(*script)) {
                // A module is named by its URL (inline ones by the page's,
                // made unique) so its imports resolve against it.
                auto url = net::URL::parse(name, &m_response.url);
                std::string moduleName = script->getAttribute("src") && url ? url->serialize()
                                                                            : m_response.url.serialize(false) + "#module-" + std::to_string(++m_inlineModules);
                modules->put(moduleName, source);
                modules->prefetch({ moduleName }, moduleOptions); // its imports, in parallel
                auto result = m_engine->evaluateModule(source, moduleName);
                if (!result)
                    std::cerr << "[error] " << result.error() << "\n";
                continue;
            }
            m_bindings->setCurrentScript(script);
            auto result = m_engine->evaluate(source, name);
            m_bindings->setCurrentScript(nullptr);
            if (!result)
                std::cerr << "[error] " << result.error() << "\n";
        }
        // Scripts inserted by scripts (loaders) run next.
        std::vector<const dom::Element*> all;
        collect(all);
        scripts.clear();
        for (const dom::Element* e : all) {
            if (!ran.contains(e))
                scripts.push_back(e);
        }
    }
    // DOMContentLoaded, load, then timers that are already due (pages
    // often finish setting up in a setTimeout(..., 0)).
    m_bindings->setReadyState("interactive");
    m_bindings->setReadyState("complete");
    auto runDueTimers = [&] {
        for (int round = 0; round < 10; ++round) {
            auto next = m_bindings->nextTimer();
            if (!next || *next > 0)
                break;
            m_bindings->runTimers();
        }
    };
    runDueTimers();
    // Requests the page made while loading (its content, often) get a few
    // seconds to come back before the first render.
    auto waitUntil = Clock::now() + std::chrono::seconds(3);
    while ((fetchesPending() || deliverFetches() > 0) && Clock::now() < waitUntil && !options.stop.stop_requested()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        if (deliverFetches() > 0) {
            refreshStylesheets();
            runDueTimers();
        }
    }
    m_forms->reindex();
    if (const dom::Element* title = findElement(*m_document, "title"))
        m_title = collapseWhitespace(textContent(*title));
}

namespace {

std::string jsonString(std::string_view s)
{
    std::string out = "\"";
    for (char c : s) {
        auto u = static_cast<unsigned char>(c);
        if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (u < 0x20) {
            char buffer[8];
            std::snprintf(buffer, sizeof buffer, "\\u%04x", u);
            out += buffer;
        } else {
            out += c;
        }
    }
    return out + "\"";
}

std::string originOf(const net::URL& url)
{
    if (url.scheme() != "http" && url.scheme() != "https")
        return "null";
    return url.scheme() + "://" + url.hostAndPort();
}

std::string lowerAscii(std::string s)
{
    for (char& c : s)
        c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    return s;
}

// A "simple" request needs no CORS preflight (Fetch standard, 4.1).
bool simpleRequest(const script::FetchRequest& r)
{
    if (r.method != "GET" && r.method != "HEAD" && r.method != "POST")
        return false;
    for (const auto& [name, value] : r.headers) {
        std::string n = lowerAscii(name);
        if (n == "accept" || n == "accept-language" || n == "content-language")
            continue;
        if (n == "content-type") {
            std::string v = lowerAscii(value.substr(0, value.find(';')));
            if (v == "application/x-www-form-urlencoded" || v == "multipart/form-data" || v == "text/plain")
                continue;
        }
        return false;
    }
    return true;
}

// Whether a cross-origin response lets `origin` read it.
bool corsAllows(const net::Response& r, const std::string& origin, bool credentials)
{
    const std::string* allowOrigin = r.headers.get("Access-Control-Allow-Origin");
    if (!allowOrigin)
        return false;
    if (*allowOrigin == "*")
        return !credentials;
    if (*allowOrigin != origin)
        return false;
    if (credentials) {
        const std::string* allowCredentials = r.headers.get("Access-Control-Allow-Credentials");
        return allowCredentials && *allowCredentials == "true";
    }
    return true;
}

} // namespace

void Page::startFetch(double id, const script::FetchRequest& request)
{
    net::URL page = m_response.url;
    net::LoadOptions options = m_fetchOptions;
    ++m_fetchRunning;
    // Finished threads are joined as new ones start.
    m_fetchThreads.emplace_back([this, id, request, page, options](std::stop_token stop) mutable {
        auto finish = [&](const std::string& json) {
            {
                std::lock_guard lock(m_fetchMutex);
                m_fetchResults.push_back({ id, json });
            }
            --m_fetchRunning;
            std::function<void()> wake;
            {
                std::lock_guard lock(m_fetchMutex);
                wake = m_fetchWake;
            }
            if (wake)
                wake();
        };
        auto fail = [&](const std::string& why) { finish("{\"error\":" + jsonString(why) + "}"); };
        auto url = net::URL::parse(request.url, &page);
        if (!url) {
            fail("invalid URL");
            return;
        }
        // Pages can't read local files (only other local files can).
        if (url->scheme() == "file" && page.scheme() != "file") {
            fail("not allowed to load local resource");
            return;
        }
        if (url->scheme() != "http" && url->scheme() != "https" && url->scheme() != "file" && url->scheme() != "data") {
            fail("unsupported URL scheme");
            return;
        }
        std::string origin = originOf(page);
        bool sameOrigin = originOf(*url) == origin && origin != "null";
        if (url->scheme() == "file" && page.scheme() == "file")
            sameOrigin = true;
        bool credentials = request.credentials == "include" || (sameOrigin && request.credentials != "omit");
        options.stop = stop;
        if (!credentials)
            options.cookies = nullptr;

        net::Request http;
        http.url = *url;
        http.method = request.method;
        http.body = request.body;
        for (const auto& [name, value] : request.headers) {
            std::string n = lowerAscii(name);
            // Headers scripts may not set.
            if (n == "host" || n == "cookie" || n == "origin" || n == "referer" || n == "connection" || n == "content-length" || n == "user-agent"
                || n.starts_with("sec-") || n.starts_with("proxy-"))
                continue;
            http.headers.add(name, value);
        }
        if (!sameOrigin) {
            http.headers.add("Origin", origin);
            if (!simpleRequest(request)) {
                // CORS preflight: ask first.
                net::Request preflight;
                preflight.url = *url;
                preflight.method = "OPTIONS";
                preflight.headers.add("Origin", origin);
                preflight.headers.add("Access-Control-Request-Method", request.method);
                std::string names;
                for (const auto& [name, value] : request.headers)
                    names += (names.empty() ? "" : ",") + lowerAscii(name);
                if (!names.empty())
                    preflight.headers.add("Access-Control-Request-Headers", names);
                net::LoadOptions preflightOptions = options;
                preflightOptions.cookies = nullptr;
                preflightOptions.cache = nullptr;
                auto answer = net::load(preflight, preflightOptions);
                bool ok = answer && answer->status >= 200 && answer->status < 300 && corsAllows(*answer, origin, credentials);
                if (ok) {
                    const std::string* methods = answer->headers.get("Access-Control-Allow-Methods");
                    ok = request.method == "GET" || request.method == "POST" || request.method == "HEAD"
                        || (methods && (methods->find('*') != std::string::npos || methods->find(request.method) != std::string::npos));
                }
                if (!ok) {
                    fail("CORS preflight did not allow the request to " + url->serialize());
                    return;
                }
            }
        }
        auto response = net::load(http, options);
        if (!response) {
            fail(response.error());
            return;
        }
        bool readable = originOf(response->url) == origin && origin != "null";
        if (response->url.scheme() == "file" || response->url.scheme() == "data")
            readable = true;
        if (!readable && !corsAllows(*response, origin, credentials)) {
            fail("CORS: " + response->url.serialize() + " doesn't allow this page to read it");
            return;
        }
        std::string json = "{\"status\":" + std::to_string(response->status) + ",\"statusText\":" + jsonString(response->reason)
            + ",\"url\":" + jsonString(response->url.serialize()) + ",\"headers\":[";
        bool first = true;
        for (const auto& h : response->headers.all()) {
            if (lowerAscii(h.name) == "set-cookie")
                continue; // never visible to scripts
            json += (first ? "" : ",") + std::string("[") + jsonString(lowerAscii(h.name)) + "," + jsonString(h.value) + "]";
            first = false;
        }
        json += "],\"body\":" + jsonString(response->body) + "}";
        finish(json);
    });
}

int Page::deliverFetches()
{
    std::vector<FetchResult> results;
    {
        std::lock_guard lock(m_fetchMutex);
        results.swap(m_fetchResults);
    }
    if (results.empty() || !m_bindings)
        return 0;
    for (auto& r : results) {
        if (r.kind == FetchResult::Kind::Import) {
            m_engine->finishImport(r.id);
        } else if (r.kind == FetchResult::Kind::Stylesheet) {
            size_t split = r.json.find('\0');
            std::string key = r.json.substr(0, split);
            m_sheetsLoading.erase(key);
            if (r.failed || split == std::string::npos) {
                m_sheetsFailed.insert(key);
            } else {
                auto url = net::URL::parse(key.substr(4));
                m_sheetCache[key] = parseSheet(r.json.substr(split + 1), url ? &*url : nullptr);
            }
            ++m_document->version; // restyle; the link gets its load event
        } else if (r.kind == FetchResult::Kind::Script) {
            auto it = m_pendingScripts.find(r.id);
            if (it == m_pendingScripts.end())
                continue;
            dom::Element* script = it->second;
            m_pendingScripts.erase(it);
            if (r.failed) {
                m_bindings->dispatch(script, "error", false);
                continue;
            }
            std::string name = net::URL::parse(*script->getAttribute("src"), &m_response.url)->serialize();
            m_engine->beginTask();
            if (isModuleScript(*script)) {
                m_modules->put(name, r.json);
                auto result = m_engine->evaluateModule(r.json, name);
                if (!result)
                    std::cerr << "[error] " << result.error() << "\n";
            } else {
                m_bindings->setCurrentScript(script);
                auto result = m_engine->evaluate(r.json, name);
                m_bindings->setCurrentScript(nullptr);
                if (!result)
                    std::cerr << "[error] " << result.error() << "\n";
            }
            m_bindings->dispatch(script, "load", false);
        } else {
            m_bindings->fetchDone(r.id, r.json);
        }
    }
    // Join threads that are done.
    if (m_fetchRunning == 0)
        m_fetchThreads.clear();
    return static_cast<int>(results.size());
}

void Page::finishBackground(FetchResult result)
{
    std::function<void()> wake;
    {
        std::lock_guard lock(m_fetchMutex);
        m_fetchResults.push_back(std::move(result));
        wake = m_fetchWake;
    }
    --m_fetchRunning;
    if (wake)
        wake();
}

void Page::scriptInserted(dom::Element& script)
{
    if (!m_engine || !runnableScript(script))
        return;
    const std::string* src = script.getAttribute("src");
    if (!src) {
        // Inline: runs right away (an empty one waits for its text).
        std::string source = textContent(script);
        if (source.empty())
            return;
        m_bindings->startedScripts.insert(&script);
        if (isModuleScript(script)) {
            std::string name = m_response.url.serialize(false) + "#module-" + std::to_string(++m_inlineModules);
            m_modules->put(name, source);
            if (auto result = m_engine->evaluateModule(source, name); !result)
                std::cerr << "[error] " << result.error() << "\n";
        } else {
            m_bindings->setCurrentScript(&script);
            if (auto result = m_engine->evaluate(source, "inline script"); !result)
                std::cerr << "[error] " << result.error() << "\n";
            m_bindings->setCurrentScript(nullptr);
        }
        return;
    }
    m_bindings->startedScripts.insert(&script);
    double id = ++m_nextScript;
    m_pendingScripts[id] = &script;
    auto url = net::URL::parse(*src, &m_response.url);
    ++m_fetchRunning;
    if (!url || (url->scheme() == "file" && m_response.url.scheme() != "file")) {
        finishBackground({ id, {}, FetchResult::Kind::Script, true });
        return;
    }
    // Downloaded (with a module's imports) in the background.
    net::LoadOptions options = m_fetchOptions;
    bool module = isModuleScript(script);
    auto modules = m_modules;
    m_fetchThreads.emplace_back([this, id, url = *url, options, module, modules](std::stop_token stop) mutable {
        options.stop = stop;
        auto response = net::load(url, options);
        if (!response || response->status >= 400) {
            finishBackground({ id, {}, FetchResult::Kind::Script, true });
            return;
        }
        if (module && modules) {
            modules->put(url.serialize(), response->body);
            modules->prefetch({ url.serialize() }, options);
        }
        finishBackground({ id, std::move(response->body), FetchResult::Kind::Script });
    });
}

bool Page::fetchesPending() const
{
    std::lock_guard lock(m_fetchMutex);
    return m_fetchRunning > 0 || !m_fetchResults.empty();
}

void Page::setFetchWake(std::function<void()> wake)
{
    std::lock_guard lock(m_fetchMutex);
    m_fetchWake = std::move(wake);
}

std::expected<std::string, std::string> Page::evaluateScript(std::string_view source)
{
    if (!m_engine)
        return std::unexpected("scripting is off");
    m_engine->beginTask();
    return m_engine->evaluate(source, "script", true);
}

bool Page::dispatchEvent(const dom::Node* target, const std::string& type)
{
    return !m_bindings || m_bindings->dispatch(target, type);
}

int Page::runTimers() { return m_bindings ? m_bindings->runTimers() : 0; }

std::optional<double> Page::nextTimer() { return m_bindings ? m_bindings->nextTimer() : std::nullopt; }

bool Page::afterScripts()
{
    if (!m_document || m_document->version == m_renderedVersion)
        return false;
    // Resize observers may change the page again: a few rounds at most.
    for (int round = 0; round < 3 && m_document->version != m_renderedVersion; ++round) {
        if (m_forms)
            m_forms->reindex();
        if (m_bindings)
            refreshStylesheets();
        m_styled = m_resolver->resolve(*m_document);
        m_styledVersion = m_document->version;
        if (const dom::Element* title = findElement(*m_document, "title"))
            m_title = collapseWhitespace(textContent(*title));
        collectImages();
        relayout();
        m_retiredResolvers.clear();
        m_renderedVersion = m_document->version;
        if (m_bindings) {
            m_bindings->layoutChanged();
            m_engine->runJobs();
        }
    }
    return true;
}

std::optional<net::Request> Page::takeNavigation()
{
    auto n = std::move(m_navigation);
    m_navigation.reset();
    return n;
}

std::optional<float> Page::takeScrollRequest()
{
    auto s = m_scrollRequest;
    m_scrollRequest.reset();
    return s;
}

} // namespace talon
