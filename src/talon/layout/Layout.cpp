#include "talon/layout/Layout.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <format>
#include <limits>
#include <optional>
#include <ostream>

namespace talon::layout {

using css::ComputedStyle;
using css::StyledNode;

namespace {

constexpr float kInfinity = std::numeric_limits<float>::infinity();

struct PositionedContext;

struct Context {
    FontProvider& fonts;
    Viewport viewport;
    const ImageSource* images = nullptr;
    PositionedContext* fixedRoot = nullptr; // the root's pending boxes; position: fixed goes here
};

// ---------------------------------------------------------------------------
// CSS value helpers
// ---------------------------------------------------------------------------

const std::string& prop(const ComputedStyle& style, std::string_view name)
{
    static const std::string empty;
    const std::string* value = style.get(name);
    return value ? *value : empty;
}

std::string lowercase(std::string_view s)
{
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c + ('a' - 'A'));
    }
    return out;
}

// Resolves a CSS length to px. Returns nullopt for auto/none/normal, for
// percentages without a definite base, and for anything we can't parse.
std::optional<float> resolveLength(std::string_view raw, float fontSize, std::optional<float> percentBase, const Viewport& vp)
{
    std::string v = lowercase(raw);
    while (!v.empty() && v.back() == ' ')
        v.pop_back();
    if (v.empty() || v == "auto" || v == "none" || v == "normal")
        return std::nullopt;

    double number = 0;
    auto [end, error] = std::from_chars(v.data(), v.data() + v.size(), number);
    if (error != std::errc())
        return std::nullopt; // calc(), min(), keywords...
    std::string_view unit(end, static_cast<size_t>(v.data() + v.size() - end));
    auto n = static_cast<float>(number);

    if (unit == "px" || (unit.empty() && n == 0))
        return n;
    if (unit == "em")
        return n * fontSize;
    if (unit == "rem")
        return n * 16;
    if (unit == "%") {
        if (!percentBase || !std::isfinite(*percentBase))
            return std::nullopt;
        return n * *percentBase / 100;
    }
    if (unit == "pt")
        return n * 4 / 3;
    if (unit == "pc")
        return n * 16;
    if (unit == "in")
        return n * 96;
    if (unit == "cm")
        return n * 96 / 2.54f;
    if (unit == "mm")
        return n * 96 / 25.4f;
    if (unit == "ex" || unit == "ch")
        return n * fontSize / 2;
    if (unit == "vw")
        return n * vp.width / 100;
    if (unit == "vh")
        return n * vp.height / 100;
    if (unit == "vmin")
        return n * std::min(vp.width, vp.height) / 100;
    if (unit == "vmax")
        return n * std::max(vp.width, vp.height) / 100;
    return std::nullopt;
}

float fontSizeOf(const ComputedStyle& style)
{
    const std::string& v = prop(style, "font-size");
    float size = 16;
    std::from_chars(v.data(), v.data() + v.size(), size);
    return size;
}

FontDescription describeFont(const ComputedStyle& style)
{
    FontDescription d;
    d.families = prop(style, "font-family");
    if (d.families.empty())
        d.families = "serif";
    d.size = fontSizeOf(style);

    std::string weight = lowercase(prop(style, "font-weight"));
    if (weight == "bold" || weight == "bolder")
        d.weight = 700;
    else if (weight == "lighter")
        d.weight = 300;
    else if (!weight.empty() && weight[0] >= '1' && weight[0] <= '9')
        std::from_chars(weight.data(), weight.data() + weight.size(), d.weight);

    std::string fontStyle = lowercase(prop(style, "font-style"));
    d.italic = fontStyle == "italic" || fontStyle.starts_with("oblique");
    return d;
}

float lineHeightOf(const ComputedStyle& style, const Font& font, const Viewport& vp)
{
    const std::string& v = prop(style, "line-height");
    float fontSize = fontSizeOf(style);
    if (!v.empty() && v != "normal") {
        float number = 0;
        auto [end, error] = std::from_chars(v.data(), v.data() + v.size(), number);
        if (error == std::errc() && end == v.data() + v.size())
            return number * fontSize; // unitless multiplier
        if (auto px = resolveLength(v, fontSize, fontSize, vp))
            return *px;
    }
    return font.lineSpacing();
}

// ---------------------------------------------------------------------------
// Box tree construction
// ---------------------------------------------------------------------------

enum class DisplayKind { Block, Inline, Atomic };

const std::string& tagOf(const StyledNode& node)
{
    return static_cast<const dom::Element*>(node.node)->tagName();
}

bool isReplaced(std::string_view tag)
{
    for (std::string_view t : { "img", "input", "textarea", "select", "video", "audio", "iframe", "canvas", "svg", "object", "embed" }) {
        if (tag == t)
            return true;
    }
    return false;
}

bool isFlexContainer(const ComputedStyle& style)
{
    const std::string& display = prop(style, "display");
    return display == "flex" || display == "inline-flex";
}

bool isOutOfFlow(const ComputedStyle& style)
{
    const std::string& position = prop(style, "position");
    return position == "absolute" || position == "fixed";
}

bool isFloating(const ComputedStyle& style)
{
    const std::string& f = prop(style, "float");
    return (f == "left" || f == "right") && !isOutOfFlow(style);
}

DisplayKind classify(const StyledNode& node)
{
    if (isOutOfFlow(node.style) || isFloating(node.style))
        return DisplayKind::Block; // floats are always block boxes
    std::string display = prop(node.style, "display");
    if (display.empty())
        display = "inline";
    bool blockLevel = !(display == "inline" || display == "contents" || display.starts_with("inline-")
                        || display == "table-cell" || display.starts_with("ruby"));
    if (isReplaced(tagOf(node)))
        return blockLevel ? DisplayKind::Block : DisplayKind::Atomic;
    if (display.starts_with("inline-") || display == "table-cell")
        return DisplayKind::Atomic; // table cells sit side by side until real table layout exists
    return blockLevel ? DisplayKind::Block : DisplayKind::Inline;
}

LayoutBox& currentRun(LayoutBox& box)
{
    if (box.children.empty() || box.children.back()->kind != LayoutBox::Kind::InlineRun) {
        auto run = std::make_unique<LayoutBox>();
        run->kind = LayoutBox::Kind::InlineRun;
        run->style = box.style;
        box.children.push_back(std::move(run));
    }
    return *box.children.back();
}

std::unique_ptr<LayoutBox> makeBox(const StyledNode& node, bool atomic);

void appendChildren(LayoutBox& box, const StyledNode& node)
{
    for (const auto& child : node.children) {
        if (child->node->isText()) {
            InlineItem item;
            item.text = static_cast<const dom::Text*>(child->node)->data();
            item.style = &node.style;
            item.node = child->node;
            currentRun(box).items.push_back(std::move(item));
            continue;
        }
        switch (classify(*child)) {
        case DisplayKind::Block:
            box.children.push_back(makeBox(*child, false));
            break;
        case DisplayKind::Inline:
            if (tagOf(*child) == "br") {
                InlineItem item;
                item.kind = InlineItem::Kind::LineBreak;
                item.style = &child->style;
                item.node = child->node;
                currentRun(box).items.push_back(std::move(item));
            } else {
                appendChildren(box, *child); // inline elements flatten into the run
            }
            break;
        case DisplayKind::Atomic: {
            InlineItem item;
            item.kind = InlineItem::Kind::Atomic;
            item.style = &child->style;
            item.node = child->node;
            item.box = makeBox(*child, true);
            currentRun(box).items.push_back(std::move(item));
            break;
        }
        }
    }
}

bool collapsesWhitespace(const ComputedStyle& style);

// In a flex container every child is its own (block) item; loose text gets
// wrapped in an anonymous item.
void appendFlexChildren(LayoutBox& box, const StyledNode& node)
{
    for (const auto& child : node.children) {
        if (child->node->isText()) {
            const std::string& text = static_cast<const dom::Text*>(child->node)->data();
            if (collapsesWhitespace(node.style) && text.find_first_not_of(" \t\n\r\f") == std::string::npos)
                continue;
            if (box.children.empty() || !box.children.back()->anonymous) {
                auto wrapper = std::make_unique<LayoutBox>();
                wrapper->anonymous = true;
                wrapper->style = box.style;
                box.children.push_back(std::move(wrapper));
            }
            InlineItem item;
            item.text = text;
            item.style = &node.style;
            item.node = child->node;
            currentRun(*box.children.back()).items.push_back(std::move(item));
            continue;
        }
        if (tagOf(*child) != "br")
            box.children.push_back(makeBox(*child, false));
    }
}

bool collapsesWhitespace(const ComputedStyle& style)
{
    const std::string& ws = prop(style, "white-space");
    return ws != "pre" && ws != "pre-wrap" && ws != "pre-line" && ws != "break-spaces";
}

bool isOnlyCollapsibleWhitespace(const LayoutBox& run)
{
    return std::all_of(run.items.begin(), run.items.end(), [](const InlineItem& item) {
        return item.kind == InlineItem::Kind::Text && collapsesWhitespace(*item.style)
            && item.text.find_first_not_of(" \t\n\r\f") == std::string::npos;
    });
}

std::unique_ptr<LayoutBox> makeBox(const StyledNode& node, bool atomic)
{
    auto box = std::make_unique<LayoutBox>();
    box->styled = &node;
    box->style = &node.style;
    box->atomic = atomic;
    box->replaced = isReplaced(tagOf(node));
    box->outOfFlow = isOutOfFlow(node.style);
    box->fixed = prop(node.style, "position") == "fixed";
    if (box->replaced) {
        // no children
    } else if (isFlexContainer(node.style)) {
        appendFlexChildren(*box, node);
    } else {
        appendChildren(*box, node);
    }

    // Whitespace between blocks ("</p>\n  <p>") must not create empty lines.
    std::erase_if(box->children, [](const auto& child) {
        return child->kind == LayoutBox::Kind::InlineRun && isOnlyCollapsibleWhitespace(*child);
    });
    return box;
}

// ---------------------------------------------------------------------------
// Box model
// ---------------------------------------------------------------------------

float borderWidth(const ComputedStyle& style, std::string_view side, float fontSize, const Viewport& vp)
{
    std::string base = "border-" + std::string(side);
    const std::string& borderStyle = prop(style, base + "-style");
    if (borderStyle.empty() || borderStyle == "none" || borderStyle == "hidden")
        return 0;
    const std::string& width = prop(style, base + "-width");
    if (width == "thin")
        return 1;
    if (width.empty() || width == "medium")
        return 3;
    if (width == "thick")
        return 5;
    return resolveLength(width, fontSize, std::nullopt, vp).value_or(3);
}

void resolveEdges(LayoutBox& box, float containingWidth, const Context& ctx)
{
    if (box.kind == LayoutBox::Kind::InlineRun || box.anonymous) {
        box.margin = box.border = box.padding = {};
        return;
    }
    const ComputedStyle& s = *box.style;
    float fs = fontSizeOf(s);
    std::optional<float> base = std::isfinite(containingWidth) ? std::optional<float>(containingWidth) : std::nullopt;
    auto length = [&](std::string_view name) { return std::max(0.f, resolveLength(prop(s, name), fs, base, ctx.viewport).value_or(0)); };
    auto margin = [&](std::string_view name) { return resolveLength(prop(s, name), fs, base, ctx.viewport).value_or(0); };

    box.margin = { margin("margin-top"), margin("margin-right"), margin("margin-bottom"), margin("margin-left") };
    box.padding = { length("padding-top"), length("padding-right"), length("padding-bottom"), length("padding-left") };
    box.border = { borderWidth(s, "top", fs, ctx.viewport), borderWidth(s, "right", fs, ctx.viewport),
                   borderWidth(s, "bottom", fs, ctx.viewport), borderWidth(s, "left", fs, ctx.viewport) };
}

float numericAttribute(const dom::Element* element, std::string_view name)
{
    const std::string* value = element ? element->getAttribute(name) : nullptr;
    float number = -1;
    if (value)
        std::from_chars(value->data(), value->data() + value->size(), number);
    return number;
}

struct Intrinsic {
    float width = 0, height = 0;
    std::optional<float> ratio; // width / height
    bool autoHeight = false;    // height follows the ratio if the width changes
};

// Size of a replaced element's content box, from CSS, the width/height
// attributes, the image's natural size or a default, keeping aspect ratio.
Intrinsic intrinsicSize(const LayoutBox& box, float containingWidth, const Context& ctx)
{
    const ComputedStyle& s = *box.style;
    const dom::Element* element = box.element();
    const std::string& tag = element->tagName();
    float fs = fontSizeOf(s);
    std::optional<float> base = std::isfinite(containingWidth) ? std::optional<float>(containingWidth) : std::nullopt;
    auto cssWidth = resolveLength(prop(s, "width"), fs, base, ctx.viewport);
    auto cssHeight = resolveLength(prop(s, "height"), fs, std::nullopt, ctx.viewport);
    if (cssWidth && prop(s, "box-sizing") == "border-box")
        cssWidth = std::max(0.f, *cssWidth - box.padding.left - box.padding.right - box.border.left - box.border.right);
    if (cssHeight && prop(s, "box-sizing") == "border-box")
        cssHeight = std::max(0.f, *cssHeight - box.padding.top - box.padding.bottom - box.border.top - box.border.bottom);

    float defaultWidth = 300, defaultHeight = 150; // video, iframe, canvas, svg...
    if (tag == "img") {
        defaultWidth = defaultHeight = 0;
    } else if (tag == "input") {
        const std::string* type = element->getAttribute("type");
        std::string t = type ? lowercase(*type) : "text";
        if (t == "hidden")
            defaultWidth = defaultHeight = 0;
        else if (t == "checkbox" || t == "radio")
            defaultWidth = defaultHeight = 13;
        else {
            defaultWidth = 150;
            defaultHeight = std::round(fs * 1.4f);
        }
    } else if (tag == "textarea") {
        defaultWidth = 200;
        defaultHeight = std::round(fs * 3);
    } else if (tag == "select") {
        defaultWidth = 100;
        defaultHeight = std::round(fs * 1.4f);
    }

    auto attribute = [&](std::string_view name) -> std::optional<float> {
        float v = numericAttribute(element, name);
        return v >= 0 ? std::optional<float>(v) : std::nullopt;
    };
    std::optional<float> naturalWidth, naturalHeight;
    if (tag == "img" && ctx.images) {
        if (auto image = ctx.images->image(*element)) {
            naturalWidth = static_cast<float>(image->width);
            naturalHeight = static_cast<float>(image->height);
        }
    }
    auto attrWidth = attribute("width"), attrHeight = attribute("height");

    Intrinsic result;
    if (naturalWidth && naturalHeight && *naturalHeight > 0)
        result.ratio = *naturalWidth / *naturalHeight;
    else if (attrWidth && attrHeight && *attrHeight > 0)
        result.ratio = *attrWidth / *attrHeight;

    // "height: auto" in CSS beats the height attribute (responsive images).
    std::optional<float> w = cssWidth ? cssWidth : (prop(s, "width") == "auto" ? std::nullopt : attrWidth);
    std::optional<float> h = cssHeight ? cssHeight : (prop(s, "height") == "auto" ? std::nullopt : attrHeight);

    if (!w && !h) {
        w = naturalWidth.value_or(defaultWidth);
        h = naturalHeight.value_or(defaultHeight);
        result.autoHeight = true;
    } else if (!w) {
        w = result.ratio ? *h * *result.ratio : naturalWidth.value_or(defaultWidth);
    } else if (!h) {
        h = result.ratio ? *w / *result.ratio : naturalHeight.value_or(defaultHeight);
        result.autoHeight = true;
    }
    result.width = *w;
    result.height = *h;
    return result;
}

float collapseMargins(float a, float b)
{
    if (a >= 0 && b >= 0)
        return std::max(a, b);
    if (a < 0 && b < 0)
        return std::min(a, b);
    return a + b;
}

void translate(LayoutBox& box, float dx, float dy)
{
    box.content.x += dx;
    box.content.y += dy;
    for (auto& line : box.lines) {
        line.rect.x += dx;
        line.rect.y += dy;
        for (auto& fragment : line.fragments) {
            fragment.rect.x += dx;
            fragment.rect.y += dy;
            fragment.baseline += dy;
            if (fragment.box)
                translate(*fragment.box, dx, dy);
        }
    }
    for (auto& child : box.children)
        translate(*child, dx, dy);
}

// The floats placed so far in one block formatting context, in page
// coordinates. Lines and later floats flow around them.
struct FloatContext {
    struct Float {
        Rect margin;
        bool left;
    };
    std::vector<Float> floats;
    float lastTop = -kInfinity; // a float can't be placed above an earlier one

    // The free span [left, right) within [x0, x1) across the band [y, y + h).
    std::pair<float, float> span(float y, float h, float x0, float x1) const
    {
        float left = x0, right = x1;
        for (const Float& f : floats) {
            if (f.margin.y < y + std::max(h, 1.f) && f.margin.bottom() > y) {
                if (f.left)
                    left = std::max(left, f.margin.right());
                else
                    right = std::min(right, f.margin.x);
            }
        }
        return { left, std::max(left, right) };
    }

    float clearance(bool left, bool right) const
    {
        float y = -kInfinity;
        for (const Float& f : floats) {
            if ((f.left && left) || (!f.left && right))
                y = std::max(y, f.margin.bottom());
        }
        return y;
    }

    std::optional<float> nextBottomBelow(float y) const
    {
        std::optional<float> best;
        for (const Float& f : floats) {
            if (f.margin.bottom() > y && (!best || f.margin.bottom() < *best))
                best = f.margin.bottom();
        }
        return best;
    }
};

// Absolutely positioned boxes waiting for their containing block to finish
// its layout, with the "static position" they'd have had in the flow.
struct PositionedContext {
    struct Pending {
        LayoutBox* box;
        float staticX, staticY;
    };
    std::vector<Pending> boxes;

    void add(LayoutBox* box, float x, float y)
    {
        for (Pending& p : boxes) {
            if (p.box == box) { // laid out again (e.g. a flex measuring pass)
                p.staticX = x;
                p.staticY = y;
                return;
            }
        }
        boxes.push_back({ box, x, y });
    }
};

struct BlockConstraints {
    std::optional<float> width;              // forced content width (flex items, absolute boxes)
    std::optional<float> height;             // forced content height
    bool shrinkToFit = false;                // inline-blocks, floats, absolute boxes
    bool root = false;                       // the root element
    FloatContext* floats = nullptr;          // the enclosing block formatting context
    PositionedContext* positioned = nullptr; // the nearest positioned ancestor's pending boxes
};

void layoutBlock(LayoutBox& box, float containingX, float borderTop, float containingWidth, const Context& ctx, const BlockConstraints& constraints);
float maxContentWidth(LayoutBox& box, const Context& ctx);
float minContentWidth(LayoutBox& box, const Context& ctx);

// Lays out an atomic inline with its margin box at (0, 0).
void layoutAtomic(LayoutBox& box, float availableWidth, const Context& ctx)
{
    resolveEdges(box, availableWidth, ctx);
    BlockConstraints constraints;
    constraints.shrinkToFit = true;
    layoutBlock(box, 0, box.margin.top, availableWidth, ctx, constraints);
}

// ---------------------------------------------------------------------------
// Inline layout: breaking inline content into lines
// ---------------------------------------------------------------------------

bool isCollapsibleSpace(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; }

std::string applyTextTransform(std::string text, const ComputedStyle& style)
{
    const std::string& transform = prop(style, "text-transform");
    if (transform == "uppercase") {
        for (char& c : text)
            c = static_cast<char>(c >= 'a' && c <= 'z' ? c - 32 : c);
    } else if (transform == "lowercase") {
        for (char& c : text)
            c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    } else if (transform == "capitalize") {
        bool start = true;
        for (char& c : text) {
            if (start && c >= 'a' && c <= 'z')
                c = static_cast<char>(c - 32);
            start = isCollapsibleSpace(c);
        }
    }
    return text;
}

class LineBreaker {
public:
    LineBreaker(const LayoutBox& run, float width, const Context& ctx, const FloatContext* floats = nullptr)
        : m_run(run)
        , m_width(width)
        , m_ctx(ctx)
        , m_floats(floats && !floats->floats.empty() && std::isfinite(width) ? floats : nullptr)
    {
        if (m_floats)
            m_strut = lineHeightOf(*run.style, ctx.fonts.font(describeFont(*run.style)), ctx.viewport);
    }

    std::vector<LineBox> run()
    {
        for (const InlineItem& item : m_run.items) {
            switch (item.kind) {
            case InlineItem::Kind::Text:
                addText(item);
                break;
            case InlineItem::Kind::LineBreak:
                finishLine(item.style, true);
                m_pendingSpace = false;
                break;
            case InlineItem::Kind::Atomic:
                addAtomic(item);
                break;
            }
        }
        finishLine(nullptr, false);
        return std::move(m_lines);
    }

private:
    void addText(const InlineItem& item)
    {
        const ComputedStyle& style = *item.style;
        const Font& font = m_ctx.fonts.font(describeFont(style));
        const std::string& ws = prop(style, "white-space");
        bool wrap = ws != "pre" && ws != "nowrap";
        std::string text = applyTextTransform(item.text, style);

        if (!collapsesWhitespace(style)) {
            // pre / pre-wrap / break-spaces: keep spaces, break at newlines.
            bool keepSpaces = ws != "pre-line";
            size_t start = 0;
            for (;;) {
                size_t newline = text.find('\n', start);
                std::string segment = text.substr(start, newline == std::string::npos ? std::string::npos : newline - start);
                std::string expanded;
                for (char c : segment)
                    expanded += c == '\t' ? std::string(8, ' ') : std::string(1, c);
                if (keepSpaces) {
                    if (!expanded.empty())
                        placeWord(expanded, font, style, item.node, wrap && ws == "pre-wrap");
                } else {
                    addCollapsed(expanded, font, style, item.node, wrap);
                }
                if (newline == std::string::npos)
                    break;
                finishLine(&style, true);
                m_pendingSpace = false;
                start = newline + 1;
            }
            return;
        }
        addCollapsed(text, font, style, item.node, wrap);
    }

    void addCollapsed(std::string_view text, const Font& font, const ComputedStyle& style, const dom::Node* node, bool wrap)
    {
        size_t i = 0;
        while (i < text.size()) {
            if (isCollapsibleSpace(text[i])) {
                m_pendingSpace = true;
                ++i;
                continue;
            }
            size_t start = i;
            while (i < text.size() && !isCollapsibleSpace(text[i]))
                ++i;
            placeWord(text.substr(start, i - start), font, style, node, wrap);
        }
    }

    void placeWord(std::string_view word, const Font& font, const ComputedStyle& style, const dom::Node* node, bool wrap)
    {
        ensureLine();
        bool lineEmpty = m_current.fragments.empty();
        float space = m_pendingSpace && !lineEmpty ? font.measure(" ") : 0;
        float width = font.measure(word);
        if (wrap && !lineEmpty && m_x + space + width > m_lineWidth) {
            finishLine(nullptr, false);
            space = 0;
        }

        Fragment* last = m_current.fragments.empty() ? nullptr : &m_current.fragments.back();
        if (last && !last->box && last->style == &style && last->node == node) {
            if (space > 0)
                last->text += ' ';
            last->text += word;
            last->rect.width += space + width;
        } else {
            Fragment fragment;
            fragment.text = std::string(word);
            fragment.rect = { m_x + space, 0, width, font.ascent() + font.descent() };
            fragment.style = &style;
            fragment.font = &font;
            fragment.node = node;
            m_current.fragments.push_back(std::move(fragment));
        }
        m_x += space + width;
        m_pendingSpace = false;
    }

    void addAtomic(const InlineItem& item)
    {
        LayoutBox& box = *item.box;
        ensureLine();
        layoutAtomic(box, m_lineWidth, m_ctx);
        Rect margin = box.marginBox();

        bool lineEmpty = m_current.fragments.empty();
        float space = m_pendingSpace && !lineEmpty ? m_ctx.fonts.font(describeFont(*item.style)).measure(" ") : 0;
        if (!lineEmpty && m_x + space + margin.width > m_lineWidth) {
            finishLine(nullptr, false);
            space = 0;
        }
        Fragment fragment;
        fragment.rect = { m_x + space, 0, margin.width, margin.height };
        fragment.style = item.style;
        fragment.node = item.node;
        fragment.box = item.box.get();
        m_current.fragments.push_back(std::move(fragment));
        m_x += space + margin.width;
        m_pendingSpace = false;
    }

    // Closes the current line: computes its height and baseline and places
    // every fragment vertically. Forced breaks (<br>) keep empty lines.
    void finishLine(const ComputedStyle* breakStyle, bool forced)
    {
        if (m_current.fragments.empty() && !forced)
            return;
        ensureLine();

        // The "strut": every line is at least as tall as the container's font.
        float above = 0, below = 0;
        auto addMetrics = [&](const ComputedStyle& style, const Font& font) {
            float lineHeight = lineHeightOf(style, font, m_ctx.viewport);
            float halfLeading = (lineHeight - (font.ascent() + font.descent())) / 2;
            above = std::max(above, font.ascent() + halfLeading);
            below = std::max(below, font.descent() + halfLeading);
        };
        addMetrics(*m_run.style, m_ctx.fonts.font(describeFont(*m_run.style)));
        if (breakStyle && m_current.fragments.empty())
            addMetrics(*breakStyle, m_ctx.fonts.font(describeFont(*breakStyle)));

        for (const Fragment& f : m_current.fragments) {
            if (f.box)
                above = std::max(above, f.rect.height);
            else
                addMetrics(*f.style, *f.font);
        }

        float baseline = m_y + above;
        for (Fragment& f : m_current.fragments) {
            f.baseline = baseline;
            f.rect.y = f.box ? baseline - f.rect.height : baseline - f.font->ascent();
        }
        float lineWidth = m_current.fragments.empty() ? 0 : m_current.fragments.back().rect.right();
        for (Fragment& f : m_current.fragments)
            f.rect.x += m_lineOffset;
        m_current.rect = { m_lineOffset, m_y, lineWidth, above + below };
        m_current.available = m_lineWidth;
        m_y += above + below;
        m_lines.push_back(std::move(m_current));
        m_current = {};
        m_x = 0;
        m_lineKnown = false;
    }

    // Works out where the current line may go, given the floats beside it.
    void ensureLine()
    {
        if (m_lineKnown)
            return;
        m_lineKnown = true;
        m_lineOffset = 0;
        m_lineWidth = m_width;
        if (!m_floats)
            return;
        float x0 = m_run.content.x;
        auto [left, right] = m_floats->span(m_run.content.y + m_y, m_strut, x0, x0 + m_width);
        m_lineOffset = left - x0;
        m_lineWidth = right - left;
    }

    const LayoutBox& m_run;
    float m_width;
    const Context& m_ctx;
    const FloatContext* m_floats = nullptr;
    float m_strut = 0;
    bool m_lineKnown = false;
    float m_lineOffset = 0;
    float m_lineWidth = 0;
    std::vector<LineBox> m_lines;
    LineBox m_current;
    float m_x = 0;
    float m_y = 0;
    bool m_pendingSpace = false;
};

void layoutInline(LayoutBox& run, const Context& ctx, const FloatContext* floats)
{
    run.lines = LineBreaker(run, run.content.width, ctx, floats).run();

    const std::string& align = prop(*run.style, "text-align");
    float factor = (align == "center" || align == "-webkit-center") ? 0.5f : (align == "right" || align == "end") ? 1.f : 0.f;

    float height = 0;
    for (LineBox& line : run.lines) {
        float dx = run.content.x;
        if (factor > 0 && std::isfinite(line.available))
            dx += std::max(0.f, line.available - line.rect.width) * factor;
        float dy = run.content.y;

        line.rect.x += dx;
        line.rect.y += dy;
        for (Fragment& f : line.fragments) {
            f.rect.x += dx;
            f.rect.y += dy;
            f.baseline += dy;
            if (f.box)
                translate(*f.box, f.rect.x, f.rect.y);
        }
        height += line.rect.height;
    }
    run.content.height = height;
}

// Intrinsic widths: max-content (no wrapping) and min-content (every
// possible line break taken, i.e. the longest word).
float intrinsicWidth(LayoutBox& box, const Context& ctx, bool minimum, bool useOwnWidth = true)
{
    if (box.kind == LayoutBox::Kind::InlineRun) {
        float widest = 0;
        for (const LineBox& line : LineBreaker(box, minimum ? 0.f : kInfinity, ctx).run())
            widest = std::max(widest, line.rect.width);
        return widest;
    }
    if (box.replaced)
        return intrinsicSize(box, kInfinity, ctx).width;

    if (!box.anonymous && useOwnWidth) {
        float fs = fontSizeOf(*box.style);
        if (auto width = resolveLength(prop(*box.style, "width"), fs, std::nullopt, ctx.viewport)) {
            if (prop(*box.style, "box-sizing") == "border-box")
                return std::max(0.f, *width - box.padding.left - box.padding.right - box.border.left - box.border.right);
            return *width;
        }
    }

    float widest = 0, total = 0;
    for (auto& child : box.children) {
        if (child->outOfFlow)
            continue;
        float w;
        if (child->kind == LayoutBox::Kind::InlineRun) {
            w = intrinsicWidth(*child, ctx, minimum);
        } else {
            resolveEdges(*child, kInfinity, ctx);
            float edges = child->margin.left + child->margin.right + child->border.left + child->border.right
                + child->padding.left + child->padding.right;
            w = intrinsicWidth(*child, ctx, minimum) + edges;
        }
        widest = std::max(widest, w);
        total += w;
    }

    // A flex row puts its items side by side.
    if (!box.anonymous && isFlexContainer(*box.style) && !prop(*box.style, "flex-direction").starts_with("column")) {
        float gap = std::max(0.f, resolveLength(prop(*box.style, "column-gap"), fontSizeOf(*box.style), std::nullopt, ctx.viewport).value_or(0));
        if (box.children.size() > 1)
            total += gap * static_cast<float>(box.children.size() - 1);
        const std::string& wrap = prop(*box.style, "flex-wrap");
        bool wraps = wrap == "wrap" || wrap == "wrap-reverse";
        return minimum && wraps ? widest : total;
    }
    return widest;
}

float maxContentWidth(LayoutBox& box, const Context& ctx) { return intrinsicWidth(box, ctx, false); }
float minContentWidth(LayoutBox& box, const Context& ctx) { return intrinsicWidth(box, ctx, true); }

// ---------------------------------------------------------------------------
// Block layout
// ---------------------------------------------------------------------------

// Whether the box starts a new block formatting context: its floats stay
// inside it, and outside floats don't flow into it.
bool establishesFormattingContext(const LayoutBox& box, const BlockConstraints& constraints)
{
    if (!constraints.floats || box.atomic || constraints.width)
        return true;
    if (box.anonymous)
        return false;
    const ComputedStyle& s = *box.style;
    if (isFloating(s))
        return true;
    for (std::string_view name : { "overflow", "overflow-x", "overflow-y" }) {
        const std::string& v = prop(s, name);
        if (!v.empty() && v != "visible" && v != "clip")
            return true;
    }
    const std::string& display = prop(s, "display");
    return display == "flow-root" || display == "flex" || display == "inline-flex" || display == "inline-block"
        || display == "table-cell" || display == "grid" || display == "inline-grid";
}

float layoutFlex(LayoutBox& box, const Context& ctx, std::optional<float> definiteHeight, PositionedContext* positioned);
void layoutPositioned(PositionedContext& pending, const Rect& containingBlock, const Context& ctx);
void layoutFloat(LayoutBox& box, FloatContext& floats, float y, float containingX, float containingWidth, const Context& ctx);

void layoutBlock(LayoutBox& box, float containingX, float borderTop, float containingWidth, const Context& ctx, const BlockConstraints& constraints)
{
    const ComputedStyle& s = *box.style;
    float fs = fontSizeOf(s);
    std::optional<float> base = std::isfinite(containingWidth) ? std::optional<float>(containingWidth) : std::nullopt;
    bool borderBoxSizing = !box.anonymous && prop(s, "box-sizing") == "border-box";
    float extrasX = box.border.left + box.border.right + box.padding.left + box.padding.right;
    float extrasY = box.border.top + box.border.bottom + box.padding.top + box.padding.bottom;

    // Width
    std::optional<float> specified = box.anonymous ? std::nullopt : resolveLength(prop(s, "width"), fs, base, ctx.viewport);
    if (specified && borderBoxSizing)
        specified = std::max(0.f, *specified - extrasX);

    std::optional<Intrinsic> intrinsic;
    if (box.replaced)
        intrinsic = intrinsicSize(box, containingWidth, ctx);

    float width;
    if (constraints.width)
        width = *constraints.width;
    else if (intrinsic)
        width = intrinsic->width;
    else if (specified)
        width = *specified;
    else if (constraints.shrinkToFit)
        width = std::min(maxContentWidth(box, ctx), containingWidth - box.margin.left - box.margin.right - extrasX);
    else
        width = containingWidth - box.margin.left - box.margin.right - extrasX;

    if (!constraints.width && !box.anonymous) {
        if (auto maxWidth = resolveLength(prop(s, "max-width"), fs, base, ctx.viewport))
            width = std::min(width, borderBoxSizing ? *maxWidth - extrasX : *maxWidth);
        if (auto minWidth = resolveLength(prop(s, "min-width"), fs, base, ctx.viewport))
            width = std::max(width, borderBoxSizing ? *minWidth - extrasX : *minWidth);
    }
    width = std::max(0.f, width);

    // margin: auto centers boxes that are narrower than their container.
    bool autoLeft = !box.anonymous && prop(s, "margin-left") == "auto";
    bool autoRight = !box.anonymous && prop(s, "margin-right") == "auto";
    if ((autoLeft || autoRight) && !box.atomic && !constraints.width && !constraints.shrinkToFit && std::isfinite(containingWidth)) {
        float remaining = containingWidth - width - extrasX - (autoLeft ? 0 : box.margin.left) - (autoRight ? 0 : box.margin.right);
        remaining = std::max(0.f, remaining);
        if (autoLeft && autoRight)
            box.margin.left = box.margin.right = remaining / 2;
        else if (autoLeft)
            box.margin.left = remaining;
        else
            box.margin.right = remaining;
    }

    box.content.x = containingX + box.margin.left + box.border.left + box.padding.left;
    box.content.y = borderTop + box.border.top + box.padding.top;
    box.content.width = width;

    FloatContext ownFloats;
    FloatContext* floats = establishesFormattingContext(box, constraints) ? &ownFloats : constraints.floats;

    // A positioned box is the containing block for absolute descendants.
    const std::string& position = box.anonymous ? prop(s, "") : prop(s, "position");
    bool positionedBox = !position.empty() && position != "static";
    PositionedContext ownPositioned;
    PositionedContext* positioned = constraints.root ? ctx.fixedRoot
        : (positionedBox || !constraints.positioned) ? &ownPositioned
                                                     : constraints.positioned;

    float contentHeight = 0;
    if (intrinsic) {
        contentHeight = intrinsic->height;
        // max-width: 100% (or a flex item) shrank the image: keep its shape.
        if (intrinsic->autoHeight && intrinsic->ratio && *intrinsic->ratio > 0 && width != intrinsic->width)
            contentHeight = width / *intrinsic->ratio;
    } else if (!box.anonymous && isFlexContainer(s)) {
        std::optional<float> definite = constraints.height;
        if (!definite) {
            if (auto h = resolveLength(prop(s, "height"), fs, std::nullopt, ctx.viewport))
                definite = borderBoxSizing ? std::max(0.f, *h - extrasY) : *h;
        }
        contentHeight = layoutFlex(box, ctx, definite, positioned);
    } else {
        // Children, top to bottom. Adjacent sibling margins collapse; floats
        // are taken out of the flow and placed at the side.
        float cursor = box.content.y;
        float pendingMargin = 0;
        for (auto& child : box.children) {
            if (child->kind == LayoutBox::Kind::InlineRun) {
                cursor += pendingMargin;
                pendingMargin = 0;
                child->content = { box.content.x, cursor, width, 0 };
                layoutInline(*child, ctx, floats);
                cursor = child->content.bottom();
                continue;
            }
            if (child->outOfFlow) {
                PositionedContext* target = child->fixed && ctx.fixedRoot ? ctx.fixedRoot : positioned;
                target->add(child.get(), box.content.x, cursor + pendingMargin);
                continue;
            }
            if (!child->anonymous && isFloating(*child->style)) {
                layoutFloat(*child, *floats, cursor + pendingMargin, box.content.x, width, ctx);
                continue;
            }

            resolveEdges(*child, width, ctx);
            float top = cursor + collapseMargins(pendingMargin, child->margin.top);
            if (!child->anonymous) {
                const std::string& clear = prop(*child->style, "clear");
                bool clearLeft = clear == "left" || clear == "both";
                bool clearRight = clear == "right" || clear == "both";
                if (clearLeft || clearRight) {
                    float below = floats->clearance(clearLeft, clearRight);
                    if (below > top - child->margin.top)
                        top = below + child->margin.top;
                }
            }

            BlockConstraints childConstraints;
            childConstraints.floats = floats;
            childConstraints.positioned = positioned;
            float childX = box.content.x, childWidth = width;
            // A new formatting context sits beside floats instead of under them.
            if (!floats->floats.empty() && establishesFormattingContext(*child, childConstraints)) {
                auto [left, right] = floats->span(top - child->margin.top, 1, box.content.x, box.content.x + width);
                childX = left;
                childWidth = right - left;
            }
            layoutBlock(*child, childX, top, childWidth, ctx, childConstraints);
            cursor = child->borderBox().bottom();
            pendingMargin = child->margin.bottom;
        }
        contentHeight = cursor + pendingMargin - box.content.y;
    }

    // A formatting context root grows to contain its floats.
    if (floats == &ownFloats) {
        float lowest = ownFloats.clearance(true, true);
        if (lowest > box.content.y + contentHeight)
            contentHeight = lowest - box.content.y;
    }

    if (constraints.height) {
        contentHeight = *constraints.height;
    } else if (!box.anonymous && !box.replaced) {
        if (auto height = resolveLength(prop(s, "height"), fs, std::nullopt, ctx.viewport))
            contentHeight = borderBoxSizing ? std::max(0.f, *height - extrasY) : *height;
        if (auto maxHeight = resolveLength(prop(s, "max-height"), fs, std::nullopt, ctx.viewport))
            contentHeight = std::min(contentHeight, borderBoxSizing ? *maxHeight - extrasY : *maxHeight);
        if (auto minHeight = resolveLength(prop(s, "min-height"), fs, std::nullopt, ctx.viewport))
            contentHeight = std::max(contentHeight, borderBoxSizing ? *minHeight - extrasY : *minHeight);
    }
    box.content.height = std::max(0.f, contentHeight);

    // Now that this box's size is known, place the absolute boxes it contains.
    if ((positioned == &ownPositioned || constraints.root) && positioned && !positioned->boxes.empty()) {
        Rect containingBlock = constraints.root ? Rect { 0, 0, ctx.viewport.width, ctx.viewport.height } : box.paddingBox();
        layoutPositioned(*positioned, containingBlock, ctx);
    }
}

// ---------------------------------------------------------------------------
// Positioning
// ---------------------------------------------------------------------------

// Lays out absolute/fixed boxes against their containing block (CSS 2
// section 10.3.7 / 10.6.4, simplified).
void layoutPositioned(PositionedContext& pending, const Rect& containingBlock, const Context& ctx)
{
    for (const auto& p : pending.boxes) {
        LayoutBox& b = *p.box;
        // Fixed boxes are always placed against the viewport.
        Rect cb = b.fixed ? Rect { 0, 0, ctx.viewport.width, ctx.viewport.height } : containingBlock;
        resolveEdges(b, cb.width, ctx);
        const ComputedStyle& s = *b.style;
        float fs = fontSizeOf(s);
        auto length = [&](std::string_view name, float base) { return resolveLength(prop(s, name), fs, base, ctx.viewport); };
        auto left = length("left", cb.width), right = length("right", cb.width);
        auto top = length("top", cb.height), bottom = length("bottom", cb.height);

        float edgesX = b.border.left + b.border.right + b.padding.left + b.padding.right;
        float edgesY = b.border.top + b.border.bottom + b.padding.top + b.padding.bottom;
        bool borderBoxSizing = prop(s, "box-sizing") == "border-box";
        auto width = length("width", cb.width);
        auto height = length("height", cb.height);
        if (width && borderBoxSizing)
            width = std::max(0.f, *width - edgesX);
        if (height && borderBoxSizing)
            height = std::max(0.f, *height - edgesY);

        BlockConstraints constraints;
        if (b.replaced) {
            // images keep their own sizing rules
        } else if (width) {
            constraints.width = *width;
        } else if (left && right) {
            constraints.width = std::max(0.f, cb.width - *left - *right - b.margin.left - b.margin.right - edgesX);
        } else {
            constraints.shrinkToFit = true;
        }
        if (!b.replaced) {
            if (height)
                constraints.height = *height;
            else if (top && bottom)
                constraints.height = std::max(0.f, cb.height - *top - *bottom - b.margin.top - b.margin.bottom - edgesY);
        }
        layoutBlock(b, 0, b.margin.top, cb.width, ctx, constraints);
        Rect margin = b.marginBox();

        // left: 0; right: 0; margin: auto centers a box with a width.
        float x;
        if (left && right && prop(s, "margin-left") == "auto" && prop(s, "margin-right") == "auto")
            x = cb.x + *left + std::max(0.f, cb.width - *left - *right - margin.width) / 2;
        else if (left)
            x = cb.x + *left;
        else if (right)
            x = cb.right() - *right - margin.width;
        else
            x = p.staticX;

        float y;
        if (top && bottom && prop(s, "margin-top") == "auto" && prop(s, "margin-bottom") == "auto")
            y = cb.y + *top + std::max(0.f, cb.height - *top - *bottom - margin.height) / 2;
        else if (top)
            y = cb.y + *top;
        else if (bottom)
            y = cb.bottom() - *bottom - margin.height;
        else
            y = p.staticY;

        translate(b, x - margin.x, y - margin.y);
    }
}

// position: relative shifts a box after layout without moving anything else.
void applyRelativeOffsets(LayoutBox& box, float containingWidth, const Context& ctx)
{
    if (box.kind == LayoutBox::Kind::Block && !box.anonymous && prop(*box.style, "position") == "relative") {
        const ComputedStyle& s = *box.style;
        float fs = fontSizeOf(s);
        auto length = [&](std::string_view name, std::optional<float> base) { return resolveLength(prop(s, name), fs, base, ctx.viewport); };
        auto left = length("left", containingWidth), right = length("right", containingWidth);
        auto top = length("top", std::nullopt), bottom = length("bottom", std::nullopt);
        float dx = left ? *left : (right ? -*right : 0);
        float dy = top ? *top : (bottom ? -*bottom : 0);
        if (dx != 0 || dy != 0)
            translate(box, dx, dy);
    }
    for (auto& child : box.children)
        applyRelativeOffsets(*child, box.content.width, ctx);
    for (auto& line : box.lines) {
        for (auto& f : line.fragments) {
            if (f.box)
                applyRelativeOffsets(*f.box, box.content.width, ctx);
        }
    }
}

// ---------------------------------------------------------------------------
// Floats
// ---------------------------------------------------------------------------

// Places a float as high as it can go at or below `y`, against the left or
// right edge, beside earlier floats if there is room, otherwise below them.
void layoutFloat(LayoutBox& box, FloatContext& floats, float y, float containingX, float containingWidth, const Context& ctx)
{
    resolveEdges(box, containingWidth, ctx);
    BlockConstraints constraints;
    constraints.shrinkToFit = true; // no float context: a float is its own formatting context
    layoutBlock(box, 0, box.margin.top, containingWidth, ctx, constraints);
    Rect margin = box.marginBox();

    const ComputedStyle& s = *box.style;
    bool left = prop(s, "float") == "left";
    float top = std::max(y, floats.lastTop);
    const std::string& clear = prop(s, "clear");
    if (clear == "left" || clear == "right" || clear == "both")
        top = std::max(top, floats.clearance(clear != "right", clear != "left"));

    float x = containingX;
    for (int guard = 0; guard < 1000; ++guard) {
        auto [l, r] = floats.span(top, margin.height, containingX, containingX + containingWidth);
        auto next = floats.nextBottomBelow(top);
        if (r - l >= margin.width - 0.01f || !next) {
            x = left ? l : r - margin.width;
            break;
        }
        top = *next;
    }
    translate(box, x - margin.x, top - margin.y);
    floats.floats.push_back({ box.marginBox(), left });
    floats.lastTop = top;
}

// ---------------------------------------------------------------------------
// Flexbox
// ---------------------------------------------------------------------------

float numberProperty(const ComputedStyle& style, std::string_view name, float fallback)
{
    const std::string& v = prop(style, name);
    float n = fallback;
    if (!v.empty())
        std::from_chars(v.data(), v.data() + v.size(), n);
    return n;
}

struct FlexItem {
    LayoutBox* box = nullptr;
    int order = 0;
    float grow = 0, shrink = 1;
    float base = 0, hypothetical = 0, target = 0;
    float minMain = 0, maxMain = kInfinity;
    float mainEdges = 0, crossEdges = 0; // margins + borders + padding
    float violation = 0;
    bool frozen = false;
    bool autoCross = true;               // no width (column) / height (row) set
    bool autoMarginBefore = false, autoMarginAfter = false;
    std::string align;
    float cross = 0;                     // outer cross size after layout
};

// Lays out a flex container's items (box.content x/y/width are set) and
// returns the container's content height.
float layoutFlex(LayoutBox& box, const Context& ctx, std::optional<float> definiteHeight, PositionedContext* positioned)
{
    const ComputedStyle& s = *box.style;
    float fs = fontSizeOf(s);
    const std::string& direction = prop(s, "flex-direction");
    bool column = direction.starts_with("column");
    bool reverse = direction.ends_with("-reverse");
    const std::string& wrapValue = prop(s, "flex-wrap");
    bool wrap = wrapValue == "wrap" || wrapValue == "wrap-reverse";
    float containerWidth = box.content.width;
    auto gap = [&](std::string_view name) {
        return std::max(0.f, resolveLength(prop(s, name), fs, containerWidth, ctx.viewport).value_or(0));
    };
    float mainGap = column ? gap("row-gap") : gap("column-gap");
    float crossGap = column ? gap("column-gap") : gap("row-gap");
    float containerMain = column ? definiteHeight.value_or(kInfinity) : containerWidth;
    std::string alignItems = prop(s, "align-items");
    if (alignItems.empty() || alignItems == "normal")
        alignItems = "stretch";
    const std::string& justify = prop(s, "justify-content");

    // Border-box sizes in CSS become content sizes here.
    auto contentSize = [](const LayoutBox& c, float value, bool horizontal) {
        if (c.anonymous || prop(*c.style, "box-sizing") != "border-box")
            return value;
        float edges = horizontal ? c.border.left + c.border.right + c.padding.left + c.padding.right
                                 : c.border.top + c.border.bottom + c.padding.top + c.padding.bottom;
        return std::max(0.f, value - edges);
    };

    std::vector<FlexItem> items;
    for (auto& child : box.children) {
        if (child->outOfFlow) {
            (child->fixed && ctx.fixedRoot ? ctx.fixedRoot : positioned)->add(child.get(), box.content.x, box.content.y);
            continue;
        }
        LayoutBox& c = *child;
        resolveEdges(c, containerWidth, ctx);
        FlexItem item;
        item.box = &c;
        float horizontal = c.margin.left + c.margin.right + c.border.left + c.border.right + c.padding.left + c.padding.right;
        float vertical = c.margin.top + c.margin.bottom + c.border.top + c.border.bottom + c.padding.top + c.padding.bottom;
        item.mainEdges = column ? vertical : horizontal;
        item.crossEdges = column ? horizontal : vertical;
        item.align = alignItems;
        if (!c.anonymous) {
            const ComputedStyle& cs = *c.style;
            item.order = static_cast<int>(numberProperty(cs, "order", 0));
            item.grow = std::max(0.f, numberProperty(cs, "flex-grow", 0));
            item.shrink = std::max(0.f, numberProperty(cs, "flex-shrink", 1));
            const std::string& self = prop(cs, "align-self");
            if (!self.empty() && self != "auto")
                item.align = self == "normal" ? "stretch" : self;
            item.autoMarginBefore = prop(cs, column ? "margin-top" : "margin-left") == "auto";
            item.autoMarginAfter = prop(cs, column ? "margin-bottom" : "margin-right") == "auto";
            item.autoCross = !resolveLength(prop(cs, column ? "width" : "height"), fontSizeOf(cs), containerWidth, ctx.viewport).has_value();
        }
        items.push_back(std::move(item));
    }
    std::stable_sort(items.begin(), items.end(), [](const FlexItem& a, const FlexItem& b) { return a.order < b.order; });

    // Lays an item out with its margin box at (0, 0); it gets moved into place later.
    auto layoutAtOrigin = [&](FlexItem& item, std::optional<float> width, std::optional<float> height) {
        BlockConstraints constraints;
        constraints.width = width;
        constraints.height = height;
        constraints.positioned = positioned;
        layoutBlock(*item.box, 0, item.box->margin.top, containerWidth, ctx, constraints);
    };

    // The width of an item in a column container.
    auto columnItemWidth = [&](const FlexItem& item) -> float {
        const LayoutBox& c = *item.box;
        if (!c.anonymous) {
            if (auto w = resolveLength(prop(*c.style, "width"), fontSizeOf(*c.style), containerWidth, ctx.viewport))
                return contentSize(c, *w, true);
        }
        float available = std::max(0.f, containerWidth - item.crossEdges);
        if (c.replaced)
            return std::min(intrinsicSize(c, containerWidth, ctx).width, available);
        if (item.align == "stretch")
            return available;
        return std::min(maxContentWidth(*item.box, ctx), available);
    };

    // 1. Flex base size and hypothetical main size of every item.
    for (FlexItem& item : items) {
        LayoutBox& c = *item.box;
        std::optional<float> basis;
        if (!c.anonymous) {
            const ComputedStyle& cs = *c.style;
            float cfs = fontSizeOf(cs);
            const std::string& b = prop(cs, "flex-basis");
            if (!b.empty() && b != "auto" && b != "content") {
                std::optional<float> percentBase = std::isfinite(containerMain) ? std::optional<float>(containerMain) : std::nullopt;
                if (auto v = resolveLength(b, cfs, percentBase, ctx.viewport))
                    basis = contentSize(c, *v, !column);
            }
            if (!basis && (b.empty() || b == "auto")) {
                auto size = column ? resolveLength(prop(cs, "height"), cfs, std::nullopt, ctx.viewport)
                                   : resolveLength(prop(cs, "width"), cfs, containerWidth, ctx.viewport);
                if (size)
                    basis = contentSize(c, *size, !column);
            }
            float minMain = 0;
            if (auto v = resolveLength(prop(cs, column ? "min-height" : "min-width"), cfs, containerWidth, ctx.viewport)) {
                minMain = contentSize(c, *v, !column);
            } else if (!column && !c.replaced) {
                // Automatic minimum: don't shrink below the longest word, or
                // below the item's own width if that is smaller.
                const std::string& overflow = prop(cs, "overflow");
                if (overflow.empty() || overflow == "visible") {
                    minMain = intrinsicWidth(c, ctx, true, false);
                    if (auto w = resolveLength(prop(cs, "width"), cfs, containerWidth, ctx.viewport))
                        minMain = std::min(minMain, contentSize(c, *w, true));
                }
            }
            item.minMain = minMain;
            if (auto v = resolveLength(prop(cs, column ? "max-height" : "max-width"), cfs, containerWidth, ctx.viewport))
                item.maxMain = contentSize(c, *v, !column);
        } else if (!column) {
            item.minMain = minContentWidth(c, ctx);
        }

        if (!basis) {
            if (column) {
                layoutAtOrigin(item, columnItemWidth(item), std::nullopt);
                basis = c.content.height;
            } else {
                basis = c.replaced ? intrinsicSize(c, containerWidth, ctx).width : maxContentWidth(c, ctx);
            }
        }
        item.base = std::max(0.f, *basis);
        item.hypothetical = std::clamp(item.base, item.minMain, std::max(item.minMain, item.maxMain));
    }

    // 2. Break items into lines.
    std::vector<std::vector<FlexItem*>> lines(1);
    float lineUsed = 0;
    for (FlexItem& item : items) {
        float outer = item.hypothetical + item.mainEdges;
        if (wrap && std::isfinite(containerMain) && !lines.back().empty() && lineUsed + mainGap + outer > containerMain) {
            lines.emplace_back();
            lineUsed = 0;
        }
        lineUsed += (lines.back().empty() ? 0 : mainGap) + outer;
        lines.back().push_back(&item);
    }

    // 3. Resolve flexible lengths: grow or shrink items to fill each line,
    //    freezing items that hit their min/max and redistributing the rest.
    for (auto& line : lines) {
        if (line.empty())
            continue;
        float gaps = mainGap * static_cast<float>(line.size() - 1);
        float used = gaps;
        for (FlexItem* i : line)
            used += i->hypothetical + i->mainEdges;
        float initialFree = std::isfinite(containerMain) ? containerMain - used : 0;
        bool growing = initialFree > 0;
        for (FlexItem* i : line) {
            i->target = i->hypothetical;
            i->frozen = initialFree == 0 || (growing ? i->grow <= 0 : i->shrink <= 0)
                || (growing && i->base > i->hypothetical) || (!growing && i->base < i->hypothetical);
        }
        for (size_t round = 0; round <= line.size(); ++round) {
            float remaining = containerMain - gaps;
            float sumGrow = 0, sumShrink = 0;
            bool anyUnfrozen = false;
            for (FlexItem* i : line) {
                if (i->frozen) {
                    remaining -= i->target + i->mainEdges;
                } else {
                    remaining -= i->base + i->mainEdges;
                    anyUnfrozen = true;
                    sumGrow += i->grow;
                    sumShrink += i->shrink * i->base;
                }
            }
            if (!anyUnfrozen)
                break;
            if (growing && sumGrow < 1 && std::abs(initialFree * sumGrow) < std::abs(remaining))
                remaining = initialFree * sumGrow;

            float totalViolation = 0;
            for (FlexItem* i : line) {
                if (i->frozen)
                    continue;
                float t = i->base;
                if (growing && sumGrow > 0)
                    t += remaining * i->grow / sumGrow;
                else if (!growing && sumShrink > 0)
                    t += remaining * i->shrink * i->base / sumShrink;
                float clamped = std::clamp(t, i->minMain, std::max(i->minMain, i->maxMain));
                i->violation = clamped - t;
                totalViolation += i->violation;
                i->target = clamped;
            }
            if (std::abs(totalViolation) < 0.01f) {
                for (FlexItem* i : line)
                    i->frozen = true;
                break;
            }
            for (FlexItem* i : line) {
                if (!i->frozen && ((totalViolation > 0 && i->violation > 0) || (totalViolation < 0 && i->violation < 0)))
                    i->frozen = true;
            }
        }
    }

    // 4. Lay items out at their main size and measure their cross size.
    for (FlexItem& item : items) {
        LayoutBox& c = *item.box;
        float main = std::max(0.f, item.target);
        if (column) {
            layoutAtOrigin(item, columnItemWidth(item), main);
            item.cross = c.marginBox().width;
        } else {
            layoutAtOrigin(item, main, std::nullopt);
            item.cross = c.marginBox().height;
        }
    }

    std::vector<float> lineCross;
    for (auto& line : lines) {
        float m = 0;
        for (FlexItem* i : line)
            m = std::max(m, i->cross);
        lineCross.push_back(m);
    }
    if (lines.size() == 1) {
        if (!column && definiteHeight)
            lineCross[0] = *definiteHeight;
        if (column)
            lineCross[0] = containerWidth;
    }

    // align-items: stretch makes row items as tall as their line.
    if (!column) {
        for (size_t l = 0; l < lines.size(); ++l) {
            for (FlexItem* i : lines[l]) {
                if (i->align != "stretch" || !i->autoCross || i->box->replaced)
                    continue;
                float height = std::max(0.f, lineCross[l] - i->crossEdges);
                if (std::abs(height - i->box->content.height) > 0.01f)
                    layoutAtOrigin(*i, std::max(0.f, i->target), height);
                i->cross = lineCross[l];
            }
        }
    }

    // 5. Place items along both axes.
    float crossOffset = 0;
    float longestMain = 0;
    for (size_t l = 0; l < lines.size(); ++l) {
        auto& line = lines[l];
        if (line.empty())
            continue;
        auto n = static_cast<float>(line.size());
        float used = mainGap * (n - 1);
        int autoMargins = 0;
        for (FlexItem* i : line) {
            used += i->target + i->mainEdges;
            autoMargins += i->autoMarginBefore + i->autoMarginAfter;
        }
        float mainSize = std::isfinite(containerMain) ? containerMain : used;
        longestMain = std::max(longestMain, used);
        float free = mainSize - used;

        float start = 0, between = mainGap, autoShare = 0;
        if (free > 0 && autoMargins > 0) {
            autoShare = free / static_cast<float>(autoMargins); // auto margins take the free space first
        } else if (justify == "center") {
            start = free / 2;
        } else if (justify == "flex-end" || justify == "end" || justify == "right") {
            start = free;
        } else if (free > 0 && justify == "space-between") {
            between += n > 1 ? free / (n - 1) : 0;
        } else if (free > 0 && justify == "space-around") {
            between += free / n;
            start = free / n / 2;
        } else if (free > 0 && justify == "space-evenly") {
            between += free / (n + 1);
            start = free / (n + 1);
        }

        float pos = start;
        for (FlexItem* i : line) {
            LayoutBox& c = *i->box;
            float outerMain = i->target + i->mainEdges;
            float mainPos = pos + (i->autoMarginBefore ? autoShare : 0);
            float placed = reverse ? mainSize - mainPos - outerMain : mainPos;

            float freeCross = lineCross[l] - i->cross;
            float crossPos = 0;
            if (i->align == "flex-end" || i->align == "end" || i->align == "self-end")
                crossPos = freeCross;
            else if (i->align == "center")
                crossPos = freeCross / 2;

            Rect margin = c.marginBox();
            float x = column ? box.content.x + crossOffset + crossPos : box.content.x + placed;
            float y = column ? box.content.y + placed : box.content.y + crossOffset + crossPos;
            translate(c, x - margin.x, y - margin.y);
            pos = mainPos + outerMain + (i->autoMarginAfter ? autoShare : 0) + between;
        }
        crossOffset += lineCross[l] + crossGap;
    }
    float totalCross = std::max(0.f, crossOffset - crossGap);

    if (column)
        return definiteHeight.value_or(longestMain);
    return totalCross;
}

std::string formatRect(const Rect& r)
{
    return std::format("({:g}, {:g}) {:g}x{:g}", std::round(r.x * 100) / 100, std::round(r.y * 100) / 100,
                       std::round(r.width * 100) / 100, std::round(r.height * 100) / 100);
}

} // namespace

FontDescription fontFor(const css::ComputedStyle& style)
{
    return describeFont(style);
}

Rect LayoutBox::paddingBox() const
{
    return { content.x - padding.left, content.y - padding.top, content.width + padding.left + padding.right,
             content.height + padding.top + padding.bottom };
}

Rect LayoutBox::borderBox() const
{
    Rect p = paddingBox();
    return { p.x - border.left, p.y - border.top, p.width + border.left + border.right, p.height + border.top + border.bottom };
}

Rect LayoutBox::marginBox() const
{
    Rect b = borderBox();
    return { b.x - margin.left, b.y - margin.top, b.width + margin.left + margin.right, b.height + margin.top + margin.bottom };
}

const dom::Element* LayoutBox::element() const
{
    return styled && styled->node->isElement() ? static_cast<const dom::Element*>(styled->node) : nullptr;
}

std::unique_ptr<LayoutBox> layoutDocument(const css::StyledNode& root, const Viewport& viewport, FontProvider& fonts,
                                          const ImageSource* images)
{
    PositionedContext rootPositioned; // the initial containing block's pending boxes
    Context ctx { fonts, viewport, images, &rootPositioned };
    auto box = makeBox(root, false);
    resolveEdges(*box, viewport.width, ctx);
    BlockConstraints constraints;
    constraints.root = true;
    layoutBlock(*box, 0, box->margin.top, viewport.width, ctx, constraints);
    applyRelativeOffsets(*box, viewport.width, ctx);
    return box;
}

void dumpLayoutTree(const LayoutBox& box, std::ostream& out, int depth)
{
    std::string indent(static_cast<size_t>(depth) * 2, ' ');
    if (box.kind == LayoutBox::Kind::InlineRun) {
        out << indent << "[lines] " << formatRect(box.content) << '\n';
        for (const LineBox& line : box.lines) {
            out << indent << "  line " << formatRect(line.rect) << '\n';
            for (const Fragment& f : line.fragments) {
                if (f.box) {
                    dumpLayoutTree(*f.box, out, depth + 2);
                    continue;
                }
                std::string text = f.text.size() > 50 ? f.text.substr(0, 47) + "..." : f.text;
                out << indent << "    \"" << text << "\" " << formatRect(f.rect) << '\n';
            }
        }
        return;
    }

    out << indent << '<' << (box.element() ? box.element()->tagName() : "anonymous") << "> " << formatRect(box.borderBox()) << '\n';
    for (const auto& child : box.children)
        dumpLayoutTree(*child, out, depth + 1);
}

} // namespace talon::layout
