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

struct Context {
    FontProvider& fonts;
    Viewport viewport;
    const ImageSource* images = nullptr;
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

DisplayKind classify(const StyledNode& node)
{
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
    if (!box->replaced)
        appendChildren(*box, node);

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
    if (box.kind == LayoutBox::Kind::InlineRun)
        return;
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

void layoutBlock(LayoutBox& box, float containingX, float borderTop, float containingWidth, const Context& ctx, bool shrinkToFit);
float maxContentWidth(LayoutBox& box, const Context& ctx);

// Lays out an atomic inline with its margin box at (0, 0).
void layoutAtomic(LayoutBox& box, float availableWidth, const Context& ctx)
{
    resolveEdges(box, availableWidth, ctx);
    layoutBlock(box, 0, box.margin.top, availableWidth, ctx, true);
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
    LineBreaker(const LayoutBox& run, float width, const Context& ctx)
        : m_run(run)
        , m_width(width)
        , m_ctx(ctx)
    {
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
        bool lineEmpty = m_current.fragments.empty();
        float space = m_pendingSpace && !lineEmpty ? font.measure(" ") : 0;
        float width = font.measure(word);
        if (wrap && !lineEmpty && m_x + space + width > m_width) {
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
        layoutAtomic(box, m_width, m_ctx);
        Rect margin = box.marginBox();

        bool lineEmpty = m_current.fragments.empty();
        float space = m_pendingSpace && !lineEmpty ? m_ctx.fonts.font(describeFont(*item.style)).measure(" ") : 0;
        if (!lineEmpty && m_x + space + margin.width > m_width) {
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
        m_current.rect = { 0, m_y, lineWidth, above + below };
        m_y += above + below;
        m_lines.push_back(std::move(m_current));
        m_current = {};
        m_x = 0;
    }

    const LayoutBox& m_run;
    float m_width;
    const Context& m_ctx;
    std::vector<LineBox> m_lines;
    LineBox m_current;
    float m_x = 0;
    float m_y = 0;
    bool m_pendingSpace = false;
};

void layoutInline(LayoutBox& run, const Context& ctx)
{
    run.lines = LineBreaker(run, run.content.width, ctx).run();

    const std::string& align = prop(*run.style, "text-align");
    float factor = (align == "center" || align == "-webkit-center") ? 0.5f : (align == "right" || align == "end") ? 1.f : 0.f;

    float height = 0;
    for (LineBox& line : run.lines) {
        float dx = run.content.x;
        if (factor > 0 && std::isfinite(run.content.width))
            dx += std::max(0.f, run.content.width - line.rect.width) * factor;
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

float maxContentWidth(LayoutBox& box, const Context& ctx)
{
    if (box.kind == LayoutBox::Kind::InlineRun) {
        float widest = 0;
        for (const LineBox& line : LineBreaker(box, kInfinity, ctx).run())
            widest = std::max(widest, line.rect.width);
        return widest;
    }
    if (box.replaced)
        return intrinsicSize(box, kInfinity, ctx).width;

    float fs = fontSizeOf(*box.style);
    if (auto width = resolveLength(prop(*box.style, "width"), fs, std::nullopt, ctx.viewport)) {
        if (prop(*box.style, "box-sizing") == "border-box")
            return std::max(0.f, *width - box.padding.left - box.padding.right - box.border.left - box.border.right);
        return *width;
    }

    float widest = 0;
    for (auto& child : box.children) {
        if (child->kind == LayoutBox::Kind::InlineRun) {
            widest = std::max(widest, maxContentWidth(*child, ctx));
        } else {
            resolveEdges(*child, kInfinity, ctx);
            float edges = child->margin.left + child->margin.right + child->border.left + child->border.right
                + child->padding.left + child->padding.right;
            widest = std::max(widest, maxContentWidth(*child, ctx) + edges);
        }
    }
    return widest;
}

// ---------------------------------------------------------------------------
// Block layout
// ---------------------------------------------------------------------------

void layoutBlock(LayoutBox& box, float containingX, float borderTop, float containingWidth, const Context& ctx, bool shrinkToFit)
{
    const ComputedStyle& s = *box.style;
    float fs = fontSizeOf(s);
    std::optional<float> base = std::isfinite(containingWidth) ? std::optional<float>(containingWidth) : std::nullopt;
    bool borderBoxSizing = prop(s, "box-sizing") == "border-box";
    float extrasX = box.border.left + box.border.right + box.padding.left + box.padding.right;
    float extrasY = box.border.top + box.border.bottom + box.padding.top + box.padding.bottom;

    // Width
    std::optional<float> specified = resolveLength(prop(s, "width"), fs, base, ctx.viewport);
    if (specified && borderBoxSizing)
        specified = std::max(0.f, *specified - extrasX);

    float width;
    std::optional<Intrinsic> intrinsic;
    if (box.replaced) {
        intrinsic = intrinsicSize(box, containingWidth, ctx);
        width = intrinsic->width;
    } else if (specified) {
        width = *specified;
    } else if (shrinkToFit) {
        width = std::min(maxContentWidth(box, ctx), containingWidth - box.margin.left - box.margin.right - extrasX);
    } else {
        width = containingWidth - box.margin.left - box.margin.right - extrasX;
    }
    if (auto maxWidth = resolveLength(prop(s, "max-width"), fs, base, ctx.viewport))
        width = std::min(width, borderBoxSizing ? *maxWidth - extrasX : *maxWidth);
    if (auto minWidth = resolveLength(prop(s, "min-width"), fs, base, ctx.viewport))
        width = std::max(width, borderBoxSizing ? *minWidth - extrasX : *minWidth);
    width = std::max(0.f, width);

    // margin: auto centers boxes that are narrower than their container.
    bool autoLeft = prop(s, "margin-left") == "auto";
    bool autoRight = prop(s, "margin-right") == "auto";
    if ((autoLeft || autoRight) && !box.atomic && std::isfinite(containingWidth)) {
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

    // Children, top to bottom. Adjacent sibling margins collapse.
    float contentHeight = 0;
    if (box.replaced) {
        contentHeight = intrinsic->height;
        // max-width: 100% shrank the image: shrink its height to match.
        if (intrinsic->autoHeight && intrinsic->ratio && *intrinsic->ratio > 0 && width != intrinsic->width)
            contentHeight = width / *intrinsic->ratio;
    } else {
        float cursor = box.content.y;
        float pendingMargin = 0;
        for (auto& child : box.children) {
            if (child->kind == LayoutBox::Kind::InlineRun) {
                cursor += pendingMargin;
                pendingMargin = 0;
                child->content = { box.content.x, cursor, width, 0 };
                layoutInline(*child, ctx);
                cursor = child->content.bottom();
            } else {
                resolveEdges(*child, width, ctx);
                float top = cursor + collapseMargins(pendingMargin, child->margin.top);
                layoutBlock(*child, box.content.x, top, width, ctx, false);
                cursor = child->borderBox().bottom();
                pendingMargin = child->margin.bottom;
            }
        }
        contentHeight = cursor + pendingMargin - box.content.y;
    }

    if (auto height = resolveLength(prop(s, "height"), fs, std::nullopt, ctx.viewport); height && !box.replaced)
        contentHeight = borderBoxSizing ? std::max(0.f, *height - extrasY) : *height;
    if (auto maxHeight = resolveLength(prop(s, "max-height"), fs, std::nullopt, ctx.viewport))
        contentHeight = std::min(contentHeight, borderBoxSizing ? *maxHeight - extrasY : *maxHeight);
    if (auto minHeight = resolveLength(prop(s, "min-height"), fs, std::nullopt, ctx.viewport))
        contentHeight = std::max(contentHeight, borderBoxSizing ? *minHeight - extrasY : *minHeight);
    box.content.height = std::max(0.f, contentHeight);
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
    Context ctx { fonts, viewport, images };
    auto box = makeBox(root, false);
    resolveEdges(*box, viewport.width, ctx);
    layoutBlock(*box, 0, box->margin.top, viewport.width, ctx, false);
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

    out << indent << '<' << (box.element() ? box.element()->tagName() : "?") << "> " << formatRect(box.borderBox()) << '\n';
    for (const auto& child : box.children)
        dumpLayoutTree(*child, out, depth + 1);
}

} // namespace talon::layout
