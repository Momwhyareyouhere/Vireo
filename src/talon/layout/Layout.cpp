#include "talon/layout/Layout.h"

#include "talon/css/Length.h"
#include "talon/svg/Svg.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <limits>
#include <optional>
#include <set>
#include <sstream>
#include <tuple>
#include <unordered_map>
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
    css::LengthContext context;
    context.fontSize = fontSize;
    if (percentBase && std::isfinite(*percentBase))
        context.percentBase = percentBase;
    context.viewportWidth = vp.width;
    context.viewportHeight = vp.height;
    return css::resolveLength(raw, context);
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

std::string_view trimWhitespace(std::string_view s)
{
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\n'))
        s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\n'))
        s.remove_suffix(1);
    return s;
}

bool isGridContainer(const ComputedStyle& style)
{
    const std::string& display = prop(style, "display");
    return display == "grid" || display == "inline-grid";
}

bool isTableBox(const ComputedStyle& style)
{
    const std::string& display = prop(style, "display");
    return display == "table" || display == "inline-table";
}

// Tables, row groups and rows: every child is its own box.
bool isTableStructure(const ComputedStyle& style)
{
    const std::string& d = prop(style, "display");
    return d == "table" || d == "inline-table" || d == "table-row-group" || d == "table-header-group"
        || d == "table-footer-group" || d == "table-row";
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
    } else if (isFlexContainer(node.style) || isGridContainer(node.style) || isTableStructure(node.style)) {
        appendFlexChildren(*box, node); // every child is an item
    } else {
        appendChildren(*box, node);
    }

    // list-style-position: inside puts the marker into the first line.
    if (!box->anonymous && prop(node.style, "display") == "list-item" && prop(node.style, "list-style-position") == "inside") {
        std::string type = prop(node.style, "list-style-type");
        std::string marker = listMarkerText(type.empty() ? "disc" : type, listItemNumber(static_cast<const dom::Element&>(*node.node)));
        if (!marker.empty()) {
            if (box->children.empty() || box->children.front()->kind != LayoutBox::Kind::InlineRun) {
                auto run = std::make_unique<LayoutBox>();
                run->kind = LayoutBox::Kind::InlineRun;
                run->style = box->style;
                box->children.insert(box->children.begin(), std::move(run));
            }
            InlineItem item;
            item.text = marker + "\xC2\xA0"; // marker, then a no-break space
            item.style = &node.style;
            item.node = node.node;
            auto& items = box->children.front()->items;
            items.insert(items.begin(), std::move(item));
        }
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
    } else if (tag == "input" || tag == "textarea" || tag == "select") {
        const Font& font = ctx.fonts.font(describeFont(s));
        float lineHeight = std::round(font.lineSpacing());
        auto number = [&](std::string_view name, int fallback) {
            const std::string* v = element->getAttribute(name);
            int n = fallback;
            if (v)
                std::from_chars(v->data(), v->data() + v->size(), n);
            return n > 0 ? n : fallback;
        };
        const std::string* type = element->getAttribute("type");
        std::string t = type ? lowercase(*type) : "text";
        if (tag == "textarea") {
            defaultWidth = font.measure("0") * static_cast<float>(number("cols", 20));
            defaultHeight = lineHeight * static_cast<float>(number("rows", 2));
        } else if (tag == "select") {
            // As wide as the longest option, plus room for the arrow.
            float widest = 0;
            auto walk = [&](auto& self, const dom::Node& n) -> void {
                for (const auto& child : n.children()) {
                    if (!child->isElement())
                        continue;
                    const auto& option = static_cast<const dom::Element&>(*child);
                    if (option.tagName() == "option") {
                        std::string text;
                        for (const auto& t2 : option.children()) {
                            if (t2->isText())
                                text += static_cast<const dom::Text&>(*t2).data();
                        }
                        widest = std::max(widest, font.measure(trimWhitespace(text)));
                    } else if (option.tagName() == "optgroup") {
                        self(self, option);
                    }
                }
            };
            walk(walk, *element);
            defaultWidth = widest + 20;
            defaultHeight = lineHeight;
        } else if (t == "hidden") {
            defaultWidth = defaultHeight = 0;
        } else if (t == "checkbox" || t == "radio") {
            defaultWidth = defaultHeight = 13;
        } else if (t == "submit" || t == "reset" || t == "button" || t == "file") {
            const std::string* value = element->getAttribute("value");
            std::string label = t == "file" ? "Choose File" : value ? *value : t == "submit" ? "Submit" : t == "reset" ? "Reset" : "";
            defaultWidth = font.measure(label);
            defaultHeight = lineHeight;
        } else {
            defaultWidth = font.measure("0") * static_cast<float>(number("size", 20));
            defaultHeight = lineHeight;
        }
    }

    auto attribute = [&](std::string_view name) -> std::optional<float> {
        if (const std::string* raw = element->getAttribute(name); raw && raw->ends_with('%'))
            return std::nullopt; // percentages aren't pixel sizes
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
    if (tag == "svg") {
        auto [w, h] = svg::naturalSize(*element);
        naturalWidth = w;
        naturalHeight = h;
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
    std::optional<float> percentHeightBase;  // the containing block's definite height, for height: N%
    bool shrinkToFit = false;                // inline-blocks, floats, absolute boxes
    bool root = false;                       // the root element
    FloatContext* floats = nullptr;          // the enclosing block formatting context
    PositionedContext* positioned = nullptr; // the nearest positioned ancestor's pending boxes
    bool centered = false;                   // parent has text-align: -webkit-center (<center>)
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
        float letterSpacing = letterSpacingOf(style, m_ctx.viewport);
        float space = m_pendingSpace && !lineEmpty ? font.measure(" ") + letterSpacing + wordSpacingOf(style, m_ctx.viewport) : 0;
        size_t characters = static_cast<size_t>(std::count_if(word.begin(), word.end(), [](char c) { return (static_cast<unsigned char>(c) & 0xC0) != 0x80; }));
        float width = font.measure(word) + letterSpacing * static_cast<float>(characters);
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

float gridIntrinsicWidth(LayoutBox& box, const Context& ctx);
float tableIntrinsicWidth(LayoutBox& box, const Context& ctx, bool minimum);

// Intrinsic widths: max-content (no wrapping) and min-content (every
// possible line break taken, i.e. the longest word).
float measureIntrinsicWidth(LayoutBox& box, const Context& ctx, bool minimum, bool useOwnWidth);

float intrinsicWidth(LayoutBox& box, const Context& ctx, bool minimum, bool useOwnWidth = true)
{
    float& cached = box.intrinsicCache[(minimum ? 2 : 0) + (useOwnWidth ? 1 : 0)];
    if (cached < 0)
        cached = measureIntrinsicWidth(box, ctx, minimum, useOwnWidth);
    return cached;
}

float measureIntrinsicWidth(LayoutBox& box, const Context& ctx, bool minimum, bool useOwnWidth)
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

    if (!box.anonymous && isGridContainer(*box.style))
        return gridIntrinsicWidth(box, ctx);
    if (!box.anonymous && isTableBox(*box.style))
        return tableIntrinsicWidth(box, ctx, minimum);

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

class TableLayout;
std::unique_ptr<TableLayout> makeTableLayout(LayoutBox& box, const Context& ctx);
float tablePreferredWidth(TableLayout& table, float available, std::optional<float> specified);
float layoutTable(TableLayout& table, float width, PositionedContext* positioned);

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
        || display == "table-cell" || display == "grid" || display == "inline-grid" || display == "table" || display == "inline-table";
}

float layoutFlex(LayoutBox& box, const Context& ctx, std::optional<float> definiteHeight, PositionedContext* positioned);
float layoutGrid(LayoutBox& box, const Context& ctx, std::optional<float> definiteHeight, PositionedContext* positioned);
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

    // Tables size themselves from their columns.
    std::unique_ptr<TableLayout> table;
    if (!box.anonymous && !box.replaced && isTableBox(s)) {
        table = makeTableLayout(box, ctx);
        if (!constraints.width) {
            float available = containingWidth - box.margin.left - box.margin.right - extrasX;
            specified = tablePreferredWidth(*table, available, specified);
        }
    }

    float width;
    if (constraints.width)
        width = *constraints.width;
    else if (intrinsic)
        width = intrinsic->width;
    else if (specified)
        width = *specified;
    else if (constraints.shrinkToFit) {
        // min(max(min-content, available), max-content)
        float available = containingWidth - box.margin.left - box.margin.right - extrasX;
        width = maxContentWidth(box, ctx);
        if (width > available)
            width = std::max(available, std::min(width, minContentWidth(box, ctx)));
    }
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
    // <center> (text-align: -webkit-center) centers narrower blocks too.
    if (constraints.centered && !autoLeft && !autoRight && !box.anonymous)
        autoLeft = autoRight = true;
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

    // This box's height, if definite before its content is laid out: forced,
    // or a length (a % needs a definite containing block). Children's
    // percentage heights resolve against it.
    std::optional<float> percentBase = constraints.root ? std::optional<float>(ctx.viewport.height) : constraints.percentHeightBase;
    std::optional<float> definiteOwnHeight = constraints.height;
    if (!definiteOwnHeight && !box.anonymous && !box.replaced) {
        if (auto h = resolveLength(prop(s, "height"), fs, percentBase, ctx.viewport))
            definiteOwnHeight = borderBoxSizing ? std::max(0.f, *h - extrasY) : *h;
    }

    float contentHeight = 0;
    if (intrinsic) {
        contentHeight = intrinsic->height;
        // max-width: 100% (or a flex item) shrank the image: keep its shape.
        if (intrinsic->autoHeight && intrinsic->ratio && *intrinsic->ratio > 0 && width != intrinsic->width)
            contentHeight = width / *intrinsic->ratio;
    } else if (table) {
        contentHeight = layoutTable(*table, width, positioned);
    } else if (!box.anonymous && (isFlexContainer(s) || isGridContainer(s))) {
        std::optional<float> definite = definiteOwnHeight;
        contentHeight = isGridContainer(s) ? layoutGrid(box, ctx, definite, positioned) : layoutFlex(box, ctx, definite, positioned);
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
            childConstraints.percentHeightBase = definiteOwnHeight;
            childConstraints.floats = floats;
            childConstraints.positioned = positioned;
            const std::string& textAlign = prop(s, "text-align");
            childConstraints.centered = textAlign == "-webkit-center" || textAlign == "-moz-center";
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
        if (definiteOwnHeight)
            contentHeight = *definiteOwnHeight;
        if (auto maxHeight = resolveLength(prop(s, "max-height"), fs, percentBase, ctx.viewport))
            contentHeight = std::min(contentHeight, borderBoxSizing ? *maxHeight - extrasY : *maxHeight);
        if (auto minHeight = resolveLength(prop(s, "min-height"), fs, percentBase, ctx.viewport))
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
// The translation part of a CSS transform: translate(), translateX/Y(),
// translate3d() and pure-translation matrix(). Percentages are of the box.
std::pair<float, float> transformTranslation(std::string_view value, const Rect& box, float fontSize, const Viewport& vp)
{
    float dx = 0, dy = 0;
    size_t pos = 0;
    while (pos < value.size()) {
        size_t open = value.find('(', pos);
        size_t close = value.find(')', open);
        if (open == std::string_view::npos || close == std::string_view::npos)
            break;
        std::string name = lowercase(trimWhitespace(value.substr(pos, open - pos)));
        std::vector<std::string> args;
        std::string current;
        for (char c : value.substr(open + 1, close - open - 1)) {
            if (c == ',') {
                args.push_back(std::string(trimWhitespace(current)));
                current.clear();
            } else {
                current += c;
            }
        }
        args.push_back(std::string(trimWhitespace(current)));
        auto x = [&](size_t i) { return i < args.size() ? resolveLength(args[i], fontSize, box.width, vp).value_or(0) : 0.f; };
        auto y = [&](size_t i) { return i < args.size() ? resolveLength(args[i], fontSize, box.height, vp).value_or(0) : 0.f; };
        if (name == "translate" || name == "translate3d") {
            dx += x(0);
            dy += args.size() > 1 ? y(1) : 0;
        } else if (name == "translatex") {
            dx += x(0);
        } else if (name == "translatey") {
            dy += y(0);
        } else if (name == "matrix" && args.size() == 6) {
            float m[6] {};
            for (size_t i = 0; i < 6; ++i)
                std::from_chars(args[i].data(), args[i].data() + args[i].size(), m[i]);
            if (std::abs(m[0] - 1) < 1e-4f && std::abs(m[3] - 1) < 1e-4f && std::abs(m[1]) < 1e-4f && std::abs(m[2]) < 1e-4f) {
                dx += m[4];
                dy += m[5];
            }
        }
        // scale(), rotate() and skew() aren't applied yet
        pos = close + 1;
    }
    return { dx, dy };
}

void applyRelativeOffsets(LayoutBox& box, float containingWidth, const Context& ctx)
{
    if (box.kind == LayoutBox::Kind::Block && !box.anonymous) {
        const std::string& transform = prop(*box.style, "transform");
        if (!transform.empty() && transform != "none") {
            auto [dx, dy] = transformTranslation(transform, box.borderBox(), fontSizeOf(*box.style), ctx.viewport);
            if (dx != 0 || dy != 0)
                translate(box, dx, dy);
        }
    }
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
                // A column container with a definite height is the base for % heights.
                std::optional<float> heightBase = column && std::isfinite(containerMain) ? std::optional<float>(containerMain) : std::nullopt;
                auto size = column ? resolveLength(prop(cs, "height"), cfs, heightBase, ctx.viewport)
                                   : resolveLength(prop(cs, "width"), cfs, containerWidth, ctx.viewport);
                if (size)
                    basis = contentSize(c, *size, !column);
            }
            float minMain = 0;
            std::optional<float> mainBase = column ? (std::isfinite(containerMain) ? std::optional<float>(containerMain) : std::nullopt) : std::optional<float>(containerWidth);
            if (auto v = resolveLength(prop(cs, column ? "min-height" : "min-width"), cfs, mainBase, ctx.viewport)) {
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
            if (auto v = resolveLength(prop(cs, column ? "max-height" : "max-width"), cfs, mainBase, ctx.viewport))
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

// ---------------------------------------------------------------------------
// CSS Grid
// ---------------------------------------------------------------------------

struct TrackBreadth {
    enum class Kind { Fixed, Percent, Fr, Auto, MinContent, MaxContent };
    Kind kind = Kind::Auto;
    float value = 0;
};

struct TrackSize {
    TrackBreadth min, max;
};

struct TrackList {
    std::vector<TrackSize> tracks;
    std::optional<size_t> autoRepeatAt; // index where repeat(auto-fill/auto-fit, ...) goes
    std::vector<TrackSize> autoRepeat;
    bool autoFit = false;
};

// Splits a track list on top-level whitespace, dropping [line names].
std::vector<std::string> trackTokens(std::string_view value)
{
    std::vector<std::string> tokens;
    std::string current;
    int depth = 0;
    bool inNames = false;
    for (char c : value) {
        if (c == '[' && depth == 0) {
            inNames = true;
            continue;
        }
        if (c == ']' && inNames) {
            inNames = false;
            continue;
        }
        if (inNames)
            continue;
        if (c == '(')
            ++depth;
        else if (c == ')')
            --depth;
        if ((c == ' ' || c == '\t' || c == '\n') && depth == 0) {
            if (!current.empty())
                tokens.push_back(std::move(current));
            current.clear();
        } else {
            current += c;
        }
    }
    if (!current.empty())
        tokens.push_back(std::move(current));
    return tokens;
}

TrackBreadth parseBreadth(std::string_view token, float fontSize, const Viewport& vp)
{
    std::string t = lowercase(token);
    if (t == "auto")
        return { TrackBreadth::Kind::Auto, 0 };
    if (t == "min-content")
        return { TrackBreadth::Kind::MinContent, 0 };
    if (t == "max-content")
        return { TrackBreadth::Kind::MaxContent, 0 };
    float n = 0;
    auto [end, error] = std::from_chars(t.data(), t.data() + t.size(), n);
    std::string_view unit(end, static_cast<size_t>(t.data() + t.size() - end));
    if (error == std::errc() && unit == "fr")
        return { TrackBreadth::Kind::Fr, n };
    if (error == std::errc() && unit == "%")
        return { TrackBreadth::Kind::Percent, n };
    if (auto px = resolveLength(t, fontSize, std::nullopt, vp))
        return { TrackBreadth::Kind::Fixed, *px };
    return { TrackBreadth::Kind::Auto, 0 };
}

std::vector<std::string> splitArguments(std::string_view inside)
{
    std::vector<std::string> args;
    std::string current;
    int depth = 0;
    for (char c : inside) {
        if (c == '(')
            ++depth;
        else if (c == ')')
            --depth;
        if (c == ',' && depth == 0) {
            args.push_back(std::string(trimWhitespace(current)));
            current.clear();
        } else {
            current += c;
        }
    }
    args.push_back(std::string(trimWhitespace(current)));
    return args;
}

TrackSize parseTrackSize(std::string_view token, float fontSize, const Viewport& vp)
{
    std::string t = lowercase(token);
    auto inside = [&](size_t prefix) { return std::string_view(t).substr(prefix, t.size() - prefix - 1); };
    if (t.starts_with("minmax(") && t.ends_with(")")) {
        auto args = splitArguments(inside(7));
        if (args.size() == 2)
            return { parseBreadth(args[0], fontSize, vp), parseBreadth(args[1], fontSize, vp) };
    }
    if (t.starts_with("fit-content(") && t.ends_with(")"))
        return { { TrackBreadth::Kind::Auto, 0 }, parseBreadth(inside(12), fontSize, vp) };
    TrackBreadth b = parseBreadth(t, fontSize, vp);
    if (b.kind == TrackBreadth::Kind::Fr)
        return { { TrackBreadth::Kind::Auto, 0 }, b };
    return { b, b };
}

TrackList parseTrackList(std::string_view value, float fontSize, const Viewport& vp)
{
    TrackList list;
    if (value.empty() || value == "none")
        return list;
    for (const std::string& token : trackTokens(value)) {
        std::string t = lowercase(token);
        if (t.starts_with("repeat(") && t.ends_with(")")) {
            auto args = splitArguments(std::string_view(t).substr(7, t.size() - 8));
            if (args.size() != 2)
                continue;
            std::vector<TrackSize> inner;
            for (const std::string& part : trackTokens(args[1]))
                inner.push_back(parseTrackSize(part, fontSize, vp));
            if (args[0] == "auto-fill" || args[0] == "auto-fit") {
                list.autoRepeatAt = list.tracks.size();
                list.autoRepeat = std::move(inner);
                list.autoFit = args[0] == "auto-fit";
                continue;
            }
            int count = 0;
            std::from_chars(args[0].data(), args[0].data() + args[0].size(), count);
            for (int i = 0; i < std::clamp(count, 0, 1000); ++i)
                list.tracks.insert(list.tracks.end(), inner.begin(), inner.end());
            continue;
        }
        list.tracks.push_back(parseTrackSize(token, fontSize, vp));
    }
    return list;
}

// Expands repeat(auto-fill, ...) to as many repetitions as fit.
std::vector<TrackSize> expandTracks(const TrackList& list, float available, float gap, size_t maxItems)
{
    std::vector<TrackSize> tracks = list.tracks;
    if (!list.autoRepeatAt || list.autoRepeat.empty())
        return tracks;
    auto fixedSize = [](const TrackSize& t) {
        if (t.max.kind == TrackBreadth::Kind::Fixed)
            return t.min.kind == TrackBreadth::Kind::Fixed ? std::max(t.min.value, t.max.value) : t.max.value;
        return t.min.kind == TrackBreadth::Kind::Fixed ? t.min.value : 0.f;
    };
    float repeatSize = 0, others = 0;
    for (const auto& t : list.autoRepeat)
        repeatSize += fixedSize(t);
    for (const auto& t : list.tracks)
        others += fixedSize(t) + gap;
    size_t count = 1;
    if (std::isfinite(available) && repeatSize > 0) {
        float per = repeatSize + gap * static_cast<float>(list.autoRepeat.size());
        count = static_cast<size_t>(std::max(1.f, std::floor((available - others + gap) / per)));
    }
    if (list.autoFit) // auto-fit: empty repetitions collapse away
        count = std::max<size_t>(1, std::min(count, maxItems));
    std::vector<TrackSize> repeated;
    for (size_t i = 0; i < std::min<size_t>(count, 1000); ++i)
        repeated.insert(repeated.end(), list.autoRepeat.begin(), list.autoRepeat.end());
    tracks.insert(tracks.begin() + static_cast<ptrdiff_t>(*list.autoRepeatAt), repeated.begin(), repeated.end());
    return tracks;
}

struct GridArea {
    int rowStart = 0, rowEnd = 0, columnStart = 0, columnEnd = 0; // 0-based, end exclusive
};

struct GridAreas {
    std::unordered_map<std::string, GridArea> areas;
    int rows = 0, columns = 0;
};

// grid-template-areas: "header header" "nav main"
GridAreas parseAreas(std::string_view value)
{
    GridAreas result;
    size_t pos = 0;
    int row = 0;
    while (true) {
        size_t open = value.find_first_of("\"'", pos); // either quote style
        if (open == std::string_view::npos)
            break;
        size_t close = value.find(value[open], open + 1);
        if (close == std::string_view::npos)
            break;
        std::istringstream words { std::string(value.substr(open + 1, close - open - 1)) };
        int column = 0;
        for (std::string name; words >> name; ++column) {
            if (name.find_first_not_of('.') == std::string::npos)
                continue; // "." is an empty cell
            auto [it, inserted] = result.areas.try_emplace(name, GridArea { row, row + 1, column, column + 1 });
            if (!inserted) {
                GridArea& a = it->second;
                a.rowStart = std::min(a.rowStart, row);
                a.rowEnd = std::max(a.rowEnd, row + 1);
                a.columnStart = std::min(a.columnStart, column);
                a.columnEnd = std::max(a.columnEnd, column + 1);
            }
        }
        result.columns = std::max(result.columns, column);
        ++row;
        pos = close + 1;
    }
    result.rows = row;
    return result;
}

struct GridLine {
    std::optional<int> line; // 0-based line index
    int span = 1;
    bool isSpan = false;
};

// One end of grid-row/grid-column: auto, 3, -1, span 2, or an area name.
GridLine parseGridLine(std::string_view raw, int explicitCount, const GridAreas& areas, bool isRow, bool isEnd)
{
    std::string v = lowercase(trimWhitespace(raw));
    GridLine result;
    if (v.empty() || v == "auto")
        return result;
    if (v.starts_with("span")) {
        int n = 1;
        std::string_view rest = trimWhitespace(std::string_view(v).substr(4));
        std::from_chars(rest.data(), rest.data() + rest.size(), n);
        result.isSpan = true;
        result.span = std::max(1, n);
        return result;
    }
    int n = 0;
    auto [end, error] = std::from_chars(v.data() + (v[0] == '+' ? 1 : 0), v.data() + v.size(), n);
    if (error == std::errc() && n != 0) {
        result.line = n > 0 ? n - 1 : std::max(0, explicitCount + 1 + n);
        return result;
    }
    // An area name, or name-start / name-end
    std::string name(trimWhitespace(raw));
    bool wantsEnd = isEnd;
    if (name.ends_with("-start")) {
        name.resize(name.size() - 6);
        wantsEnd = false;
    } else if (name.ends_with("-end")) {
        name.resize(name.size() - 4);
        wantsEnd = true;
    }
    if (auto it = areas.areas.find(name); it != areas.areas.end()) {
        const GridArea& a = it->second;
        result.line = isRow ? (wantsEnd ? a.rowEnd : a.rowStart) : (wantsEnd ? a.columnEnd : a.columnStart);
    }
    return result;
}

// Start and span along one axis; start is nullopt for auto placement.
std::pair<std::optional<int>, int> resolvePlacement(const GridLine& start, const GridLine& end)
{
    if (start.line && end.line) {
        int a = *start.line, b = *end.line;
        if (a == b)
            b = a + 1;
        return { std::min(a, b), std::abs(b - a) };
    }
    if (start.line)
        return { *start.line, end.isSpan ? end.span : 1 };
    if (end.line) {
        int span = start.isSpan ? start.span : 1;
        return { std::max(0, *end.line - span), span };
    }
    return { std::nullopt, start.isSpan ? start.span : (end.isSpan ? end.span : 1) };
}

struct GridItem {
    LayoutBox* box = nullptr;
    std::optional<int> row, column;
    int rowSpan = 1, columnSpan = 1;
    float minContent = 0, maxContent = 0; // outer widths
};

struct Contribution {
    int start, span;
    float minContent, maxContent;
};

// The grid track sizing algorithm, simplified: fixed and percentage tracks,
// then content-sized tracks (from items spanning them), then fr tracks
// share what's left.
std::vector<float> sizeTracks(const std::vector<TrackSize>& tracks, float available, float gap, const std::vector<Contribution>& items, float percentBase)
{
    using Kind = TrackBreadth::Kind;
    size_t n = tracks.size();
    std::vector<float> base(n, 0), limit(n, 0);
    auto resolve = [&](const TrackBreadth& b) -> std::optional<float> {
        if (b.kind == Kind::Fixed)
            return b.value;
        if (b.kind == Kind::Percent && std::isfinite(percentBase))
            return percentBase * b.value / 100;
        return std::nullopt;
    };
    auto isFlexible = [&](size_t i) { return tracks[i].max.kind == Kind::Fr; };

    for (size_t i = 0; i < n; ++i) {
        if (auto v = resolve(tracks[i].min))
            base[i] = *v;
        if (auto v = resolve(tracks[i].max))
            limit[i] = *v;
    }

    // Items spanning one track size content-based tracks directly.
    for (const auto& item : items) {
        if (item.span != 1 || item.start < 0 || static_cast<size_t>(item.start) >= n)
            continue;
        size_t i = static_cast<size_t>(item.start);
        const TrackSize& t = tracks[i];
        if (t.min.kind == Kind::Auto || t.min.kind == Kind::MinContent)
            base[i] = std::max(base[i], item.minContent);
        else if (t.min.kind == Kind::MaxContent)
            base[i] = std::max(base[i], item.maxContent);
        if (t.max.kind == Kind::Auto || t.max.kind == Kind::MaxContent || t.max.kind == Kind::Fr)
            limit[i] = std::max(limit[i], item.maxContent);
        else if (t.max.kind == Kind::MinContent)
            limit[i] = std::max(limit[i], item.minContent);
    }
    // Items spanning several non-flexible tracks share their size out.
    for (const auto& item : items) {
        if (item.span < 2 || item.start < 0)
            continue;
        size_t first = static_cast<size_t>(item.start), last = std::min(n, first + static_cast<size_t>(item.span));
        bool flexible = false;
        float baseSum = gap * static_cast<float>(last - first - 1), limitSum = baseSum;
        std::vector<size_t> intrinsic;
        for (size_t i = first; i < last; ++i) {
            flexible = flexible || isFlexible(i);
            baseSum += base[i];
            limitSum += std::max(base[i], limit[i]);
            if (!resolve(tracks[i].min))
                intrinsic.push_back(i);
        }
        if (flexible || intrinsic.empty())
            continue;
        float extraBase = std::max(0.f, item.minContent - baseSum) / static_cast<float>(intrinsic.size());
        float extraLimit = std::max(0.f, item.maxContent - limitSum) / static_cast<float>(intrinsic.size());
        for (size_t i : intrinsic) {
            base[i] += extraBase;
            limit[i] = std::max(limit[i], base[i]) + extraLimit;
        }
    }
    for (size_t i = 0; i < n; ++i) {
        if (!isFlexible(i))
            limit[i] = std::max(limit[i], base[i]);
    }

    float gaps = n > 1 ? gap * static_cast<float>(n - 1) : 0;
    std::vector<float> size = base;
    if (!std::isfinite(available)) {
        // Sizing for max-content: every track gets its content size.
        for (size_t i = 0; i < n; ++i)
            size[i] = std::max(base[i], limit[i]);
        return size;
    }

    // Grow content-sized tracks toward their limits with the free space.
    float used = gaps;
    for (float b : size)
        used += b;
    float free = available - used;
    for (int round = 0; round < 8 && free > 0.01f; ++round) {
        std::vector<size_t> growable;
        for (size_t i = 0; i < n; ++i) {
            if (!isFlexible(i) && size[i] < limit[i])
                growable.push_back(i);
        }
        if (growable.empty())
            break;
        float share = free / static_cast<float>(growable.size());
        for (size_t i : growable) {
            float grow = std::min(share, limit[i] - size[i]);
            size[i] += grow;
            free -= grow;
        }
    }

    // With no fr tracks, auto tracks stretch to fill the rest
    // (justify-content / align-content: normal).
    bool anyFlexible = false;
    for (size_t i = 0; i < n; ++i)
        anyFlexible = anyFlexible || isFlexible(i);
    if (!anyFlexible && free > 0.01f) {
        std::vector<size_t> autoTracks;
        for (size_t i = 0; i < n; ++i) {
            if (tracks[i].max.kind == Kind::Auto)
                autoTracks.push_back(i);
        }
        for (size_t i : autoTracks)
            size[i] += free / static_cast<float>(autoTracks.size());
    }

    // fr tracks share what's left after everything else.
    float frTotal = 0, nonFlexible = gaps;
    for (size_t i = 0; i < n; ++i) {
        if (isFlexible(i))
            frTotal += tracks[i].max.value;
        else
            nonFlexible += size[i];
    }
    if (frTotal > 0) {
        float leftover = std::max(0.f, available - nonFlexible);
        float frSize = leftover / std::max(frTotal, 1.f);
        for (size_t i = 0; i < n; ++i) {
            if (isFlexible(i))
                size[i] = std::max(base[i], frSize * tracks[i].max.value);
        }
    }
    return size;
}

class GridLayout {
public:
    GridLayout(LayoutBox& box, const Context& ctx, PositionedContext* positioned)
        : m_box(box), m_ctx(ctx), m_style(*box.style), m_positioned(positioned)
    {
    }

    // Places items into cells and sizes the columns for `width`.
    void placeAndSizeColumns(float width)
    {
        float fs = fontSizeOf(m_style);
        auto gap = [&](std::string_view name) {
            return std::max(0.f, resolveLength(prop(m_style, name), fs, std::isfinite(width) ? std::optional<float>(width) : std::nullopt, m_ctx.viewport).value_or(0));
        };
        m_columnGap = gap("column-gap");
        m_rowGap = gap("row-gap");

        GridAreas areas = parseAreas(prop(m_style, "grid-template-areas"));
        TrackList columns = parseTrackList(prop(m_style, "grid-template-columns"), fs, m_ctx.viewport);
        TrackList rows = parseTrackList(prop(m_style, "grid-template-rows"), fs, m_ctx.viewport);
        size_t inFlow = 0;
        for (auto& child : m_box.children)
            inFlow += !child->outOfFlow;
        m_columnTracks = expandTracks(columns, width, m_columnGap, inFlow);
        m_rowTracks = expandTracks(rows, kInfinity, m_rowGap, inFlow);
        int explicitColumns = std::max(static_cast<int>(m_columnTracks.size()), areas.columns);
        int explicitRows = std::max(static_cast<int>(m_rowTracks.size()), areas.rows);

        // Resolve each item's lines.
        m_items.clear();
        for (auto& child : m_box.children) {
            if (child->outOfFlow) {
                if (m_positioned)
                    (child->fixed && m_ctx.fixedRoot ? m_ctx.fixedRoot : m_positioned)->add(child.get(), m_box.content.x, m_box.content.y);
                continue;
            }
            GridItem item;
            item.box = child.get();
            if (!child->anonymous) {
                const ComputedStyle& cs = *child->style;
                auto line = [&](std::string_view name, int count, bool row, bool end) {
                    return parseGridLine(prop(cs, name), count, areas, row, end);
                };
                std::tie(item.row, item.rowSpan) = resolvePlacement(line("grid-row-start", explicitRows, true, false), line("grid-row-end", explicitRows, true, true));
                std::tie(item.column, item.columnSpan) = resolvePlacement(line("grid-column-start", explicitColumns, false, false), line("grid-column-end", explicitColumns, false, true));
            }
            m_items.push_back(item);
        }
        autoPlace(explicitColumns);

        // Column tracks: explicit ones, then implicit ones from grid-auto-columns.
        TrackSize autoColumn = parseTrackSize(firstToken(prop(m_style, "grid-auto-columns")), fs, m_ctx.viewport);
        m_autoRow = parseTrackSize(firstToken(prop(m_style, "grid-auto-rows")), fs, m_ctx.viewport);
        while (static_cast<int>(m_columnTracks.size()) < m_columnCount)
            m_columnTracks.push_back(autoColumn);

        std::vector<Contribution> contributions;
        for (GridItem& item : m_items) {
            LayoutBox& c = *item.box;
            resolveEdges(c, std::isfinite(width) ? width : 0.f, m_ctx);
            float edges = c.margin.left + c.margin.right + c.border.left + c.border.right + c.padding.left + c.padding.right;
            if (c.replaced) {
                item.minContent = item.maxContent = intrinsicSize(c, width, m_ctx).width + edges;
            } else {
                item.minContent = minContentWidth(c, m_ctx) + edges;
                item.maxContent = maxContentWidth(c, m_ctx) + edges;
            }
            contributions.push_back({ *item.column, item.columnSpan, item.minContent, item.maxContent });
        }
        m_columns = sizeTracks(m_columnTracks, width, m_columnGap, contributions, width);
    }

    float totalColumnWidth() const
    {
        float total = m_columns.size() > 1 ? m_columnGap * static_cast<float>(m_columns.size() - 1) : 0;
        for (float c : m_columns)
            total += c;
        return total;
    }

    // Lays out the items in their cells; returns the content height.
    float layout(std::optional<float> definiteHeight)
    {
        placeAndSizeColumns(m_box.content.width);
        std::vector<float> columnStart = starts(m_columns, m_columnGap);

        while (static_cast<int>(m_rowTracks.size()) < m_rowCount)
            m_rowTracks.push_back(m_autoRow);

        // Lay items out at their column width to learn their heights.
        std::vector<Contribution> rowContributions;
        for (GridItem& item : m_items) {
            layoutItem(item, areaWidth(item), std::nullopt);
            float height = item.box->marginBox().height;
            rowContributions.push_back({ *item.row, item.rowSpan, height, height });
        }
        float available = definiteHeight.value_or(kInfinity);
        m_rows = sizeTracks(m_rowTracks, available, m_rowGap, rowContributions, available);
        if (!definiteHeight) {
            // Without a definite height, fr rows are as tall as their content.
            for (size_t i = 0; i < m_rows.size(); ++i) {
                float content = 0;
                for (const auto& c : rowContributions) {
                    if (c.start == static_cast<int>(i) && c.span == 1)
                        content = std::max(content, c.maxContent);
                }
                m_rows[i] = std::max(m_rows[i], content);
            }
        }
        if (definiteHeight) {
            // align-content: normal/stretch gives the space left to auto rows.
            std::string alignContent = prop(m_style, "align-content");
            if (alignContent.empty() || alignContent == "normal" || alignContent == "stretch") {
                float used = m_rows.size() > 1 ? m_rowGap * static_cast<float>(m_rows.size() - 1) : 0;
                std::vector<size_t> autoRows;
                for (size_t i = 0; i < m_rows.size(); ++i) {
                    used += m_rows[i];
                    if (i < m_rowTracks.size() && m_rowTracks[i].max.kind == TrackBreadth::Kind::Auto)
                        autoRows.push_back(i);
                }
                float free = *definiteHeight - used;
                if (free > 0.5f && !autoRows.empty()) {
                    for (size_t i : autoRows)
                        m_rows[i] += free / static_cast<float>(autoRows.size());
                }
            }
        }
        std::vector<float> rowStart = starts(m_rows, m_rowGap);

        for (GridItem& item : m_items) {
            LayoutBox& c = *item.box;
            float width = areaWidth(item);
            float height = span(m_rows, m_rowGap, *item.row, item.rowSpan);
            std::string alignSelf = selfAlignment(c, "align-self", "align-items");
            bool autoHeight = c.anonymous || !resolveLength(prop(*c.style, "height"), fontSizeOf(*c.style), std::nullopt, m_ctx.viewport);
            if (alignSelf == "stretch" && autoHeight && !c.replaced) {
                float edges = c.margin.top + c.margin.bottom + c.border.top + c.border.bottom + c.padding.top + c.padding.bottom;
                layoutItem(item, width, std::max(0.f, height - edges));
            }
            Rect margin = c.marginBox();
            std::string justifySelf = selfAlignment(c, "justify-self", "justify-items");
            float x = m_box.content.x + columnStart[static_cast<size_t>(*item.column)] + offset(justifySelf, width - margin.width);
            float y = m_box.content.y + rowStart[static_cast<size_t>(*item.row)] + offset(alignSelf, height - margin.height);
            translate(c, x - margin.x, y - margin.y);
        }

        float total = m_rows.size() > 1 ? m_rowGap * static_cast<float>(m_rows.size() - 1) : 0;
        for (float r : m_rows)
            total += r;
        return definiteHeight.value_or(total);
    }

private:
    static std::string firstToken(const std::string& value)
    {
        auto tokens = trackTokens(value);
        return tokens.empty() ? "auto" : tokens[0];
    }

    static std::vector<float> starts(const std::vector<float>& sizes, float gap)
    {
        std::vector<float> out;
        float pos = 0;
        for (float s : sizes) {
            out.push_back(pos);
            pos += s + gap;
        }
        out.push_back(pos);
        return out;
    }

    static float span(const std::vector<float>& sizes, float gap, int start, int count)
    {
        float total = 0;
        for (int i = start; i < start + count && i < static_cast<int>(sizes.size()); ++i)
            total += sizes[static_cast<size_t>(i)] + (i > start ? gap : 0);
        return total;
    }

    float areaWidth(const GridItem& item) const { return span(m_columns, m_columnGap, *item.column, item.columnSpan); }

    std::string selfAlignment(const LayoutBox& c, std::string_view self, std::string_view items) const
    {
        std::string v = c.anonymous ? std::string() : prop(*c.style, self);
        if (v.empty() || v == "auto")
            v = prop(m_style, items);
        if (v.empty() || v == "normal")
            v = c.replaced ? "start" : "stretch";
        return v;
    }

    static float offset(const std::string& alignment, float free)
    {
        if (alignment == "center")
            return free / 2;
        if (alignment == "end" || alignment == "flex-end" || alignment == "self-end" || alignment == "right")
            return free;
        return 0;
    }

    void layoutItem(GridItem& item, float width, std::optional<float> height)
    {
        LayoutBox& c = *item.box;
        BlockConstraints constraints;
        constraints.positioned = m_positioned;
        constraints.height = height;
        std::string justifySelf = selfAlignment(c, "justify-self", "justify-items");
        bool autoWidth = c.anonymous || !resolveLength(prop(*c.style, "width"), fontSizeOf(*c.style), width, m_ctx.viewport);
        float edges = c.margin.left + c.margin.right + c.border.left + c.border.right + c.padding.left + c.padding.right;
        if (c.replaced) {
            // images keep their own size
        } else if (autoWidth && justifySelf == "stretch") {
            constraints.width = std::max(0.f, width - edges);
        } else if (autoWidth) {
            constraints.width = std::min(std::max(0.f, item.maxContent - edges), std::max(0.f, width - edges));
        }
        if (!constraints.width && !c.replaced)
            constraints.shrinkToFit = true;
        layoutBlock(c, 0, c.margin.top, width, m_ctx, constraints);
    }

    bool fits(int row, int column, int rowSpan, int columnSpan) const
    {
        if (column < 0 || column + columnSpan > m_columnCount)
            return false;
        for (int r = row; r < row + rowSpan; ++r) {
            for (int c = column; c < column + columnSpan; ++c) {
                if (r < static_cast<int>(m_occupied.size()) && m_occupied[static_cast<size_t>(r)][static_cast<size_t>(c)])
                    return false;
            }
        }
        return true;
    }

    void occupy(const GridItem& item)
    {
        int rowEnd = *item.row + item.rowSpan;
        while (static_cast<int>(m_occupied.size()) < rowEnd)
            m_occupied.emplace_back(static_cast<size_t>(m_columnCount), false);
        for (int r = *item.row; r < rowEnd; ++r) {
            for (int c = *item.column; c < *item.column + item.columnSpan && c < m_columnCount; ++c)
                m_occupied[static_cast<size_t>(r)][static_cast<size_t>(c)] = true;
        }
        m_rowCount = std::max(m_rowCount, rowEnd);
    }

    // The auto-placement algorithm (row-major, "sparse").
    void autoPlace(int explicitColumns)
    {
        m_columnCount = std::max(1, explicitColumns);
        m_rowCount = 0;
        for (const GridItem& item : m_items) {
            if (item.column)
                m_columnCount = std::max(m_columnCount, *item.column + item.columnSpan);
            else
                m_columnCount = std::max(m_columnCount, item.columnSpan);
        }
        m_occupied.clear();

        // 1. Fully placed items, 2. items locked to a row.
        for (GridItem& item : m_items) {
            if (item.row && item.column)
                occupy(item);
        }
        for (GridItem& item : m_items) {
            if (item.row && !item.column) {
                int c = 0;
                while (!fits(*item.row, c, item.rowSpan, item.columnSpan) && c + item.columnSpan < m_columnCount)
                    ++c;
                item.column = c;
                occupy(item);
            }
        }
        // 3. Everything else, in order, from a moving cursor.
        int cursorRow = 0, cursorColumn = 0;
        for (GridItem& item : m_items) {
            if (item.row)
                continue;
            if (item.column) {
                if (*item.column < cursorColumn)
                    ++cursorRow;
                int r = cursorRow;
                while (!fits(r, *item.column, item.rowSpan, item.columnSpan))
                    ++r;
                item.row = r;
                cursorRow = r;
                cursorColumn = *item.column;
            } else {
                int r = cursorRow, c = cursorColumn;
                while (!fits(r, c, item.rowSpan, item.columnSpan)) {
                    if (++c + item.columnSpan > m_columnCount) {
                        c = 0;
                        ++r;
                    }
                }
                item.row = r;
                item.column = c;
                cursorRow = r;
                cursorColumn = c + item.columnSpan;
            }
            occupy(item);
        }
    }

    LayoutBox& m_box;
    const Context& m_ctx;
    const ComputedStyle& m_style;
    PositionedContext* m_positioned;
    float m_columnGap = 0, m_rowGap = 0;
    std::vector<TrackSize> m_columnTracks, m_rowTracks;
    TrackSize m_autoRow;
    std::vector<GridItem> m_items;
    std::vector<float> m_columns, m_rows;
    std::vector<std::vector<bool>> m_occupied;
    int m_columnCount = 1, m_rowCount = 0;
};

float layoutGrid(LayoutBox& box, const Context& ctx, std::optional<float> definiteHeight, PositionedContext* positioned)
{
    return GridLayout(box, ctx, positioned).layout(definiteHeight);
}

float gridIntrinsicWidth(LayoutBox& box, const Context& ctx)
{
    GridLayout grid(box, ctx, nullptr);
    grid.placeAndSizeColumns(kInfinity);
    return grid.totalColumnWidth();
}

// ---------------------------------------------------------------------------
// Tables (the "automatic table layout" algorithm, simplified)
// ---------------------------------------------------------------------------

class TableLayout {
public:
    TableLayout(LayoutBox& table, const Context& ctx, PositionedContext* positioned)
        : m_table(table), m_ctx(ctx), m_positioned(positioned)
    {
        const ComputedStyle& s = *table.style;
        if (prop(s, "border-collapse") != "collapse") {
            std::istringstream spacing { prop(s, "border-spacing") };
            std::string h, v;
            spacing >> h >> v;
            float fs = fontSizeOf(s);
            m_spacingX = std::max(0.f, resolveLength(h, fs, std::nullopt, ctx.viewport).value_or(0));
            m_spacingY = v.empty() ? m_spacingX : std::max(0.f, resolveLength(v, fs, std::nullopt, ctx.viewport).value_or(0));
        }
        collect();
        measure();
    }

    // The table's content width when its width is auto (shrink-to-fit,
    // like a float) or given.
    float preferredWidth(float available, std::optional<float> specified) const
    {
        float minimum = sum(m_columnMin) + spacingTotal();
        float maximum = sum(m_columnMax) + spacingTotal();
        if (specified)
            return std::max(*specified, minimum);
        return std::max(minimum, std::min(maximum, available));
    }

    float intrinsicWidth(bool minimum) const
    {
        return (minimum ? sum(m_columnMin) : sum(m_columnMax)) + spacingTotal();
    }

    void setPositioned(PositionedContext* positioned) { m_positioned = positioned; }

    // Lays out captions, rows and cells; returns the content height.
    float layout(float width)
    {
        if (m_positioned) {
            for (LayoutBox* b : m_outOfFlow)
                (b->fixed && m_ctx.fixedRoot ? m_ctx.fixedRoot : m_positioned)->add(b, m_table.content.x, m_table.content.y);
        }
        std::vector<float> columns = columnWidths(width);
        float x0 = m_table.content.x, y = m_table.content.y;

        for (LayoutBox* caption : m_captions) {
            resolveEdges(*caption, width, m_ctx);
            BlockConstraints constraints;
            constraints.positioned = m_positioned;
            layoutBlock(*caption, x0, y + caption->margin.top, width, m_ctx, constraints);
            y = caption->marginBox().bottom();
        }

        std::vector<float> columnX;
        float x = x0 + m_spacingX;
        for (float w : columns) {
            columnX.push_back(x);
            x += w + m_spacingX;
        }
        columnX.push_back(x);
        auto spanWidth = [&](const Cell& c) {
            return columnX[static_cast<size_t>(c.column + c.columnSpan)] - columnX[static_cast<size_t>(c.column)] - m_spacingX;
        };

        // Lay cells out at their width; rows are as tall as their tallest cell.
        std::vector<float> rowHeight(m_rows.size(), 0);
        for (size_t r = 0; r < m_rows.size(); ++r) {
            if (LayoutBox* row = m_rows[r].box; row && !row->anonymous) {
                if (auto h = resolveLength(prop(*row->style, "height"), fontSizeOf(*row->style), std::nullopt, m_ctx.viewport))
                    rowHeight[r] = *h;
            }
        }
        for (Cell& cell : m_cells) {
            layoutCell(cell, spanWidth(cell), std::nullopt);
            cell.naturalHeight = cell.box->content.height;
            if (cell.rowSpan == 1)
                rowHeight[static_cast<size_t>(cell.row)] = std::max(rowHeight[static_cast<size_t>(cell.row)], cell.box->marginBox().height);
        }
        for (Cell& cell : m_cells) {
            if (cell.rowSpan < 2)
                continue;
            size_t last = static_cast<size_t>(cell.row + cell.rowSpan - 1);
            float spanned = m_spacingY * static_cast<float>(cell.rowSpan - 1);
            for (size_t r = static_cast<size_t>(cell.row); r <= last; ++r)
                spanned += rowHeight[r];
            float needed = cell.box->marginBox().height;
            if (needed > spanned)
                rowHeight[last] += needed - spanned;
        }

        std::vector<float> rowY;
        float rowTop = y + m_spacingY;
        for (float h : rowHeight) {
            rowY.push_back(rowTop);
            rowTop += h + m_spacingY;
        }
        rowY.push_back(rowTop);

        // Stretch cells to their rows, align their content, move them into place.
        for (Cell& cell : m_cells) {
            LayoutBox& c = *cell.box;
            float height = rowY[static_cast<size_t>(cell.row + cell.rowSpan)] - rowY[static_cast<size_t>(cell.row)] - m_spacingY;
            float edges = c.margin.top + c.margin.bottom + c.border.top + c.border.bottom + c.padding.top + c.padding.bottom;
            float contentHeight = std::max(cell.naturalHeight, height - edges);
            // Laying the cell out again at the row's height only matters for
            // children with percentage heights; otherwise just stretch it.
            // (Re-laying out every cell doubles the work per nesting level:
            // Wikipedia's navboxes nest tables ten deep.)
            if (contentHeight > cell.naturalHeight + 0.01f && hasPercentHeightChild(c))
                layoutCell(cell, spanWidth(cell), contentHeight);
            else
                c.content.height = contentHeight;

            std::string align = c.anonymous ? "middle" : prop(*c.style, "vertical-align");
            float free = contentHeight - cell.naturalHeight;
            float shift = align == "top" || align == "baseline" || align == "text-top" ? 0 : align == "bottom" ? free : free / 2;
            if (shift > 0) {
                for (auto& child : c.children)
                    translate(*child, 0, shift);
            }
            Rect margin = c.marginBox();
            translate(c, columnX[static_cast<size_t>(cell.column)] - margin.x, rowY[static_cast<size_t>(cell.row)] - margin.y);
        }

        // Rows and row groups wrap their cells (for their backgrounds).
        float rowWidth = columnX.back() - columnX.front() - m_spacingX;
        for (size_t r = 0; r < m_rows.size(); ++r) {
            if (LayoutBox* row = m_rows[r].box) {
                row->margin = row->border = row->padding = {};
                row->content = { columnX.front(), rowY[r], rowWidth, rowHeight[r] };
            }
        }
        for (auto& [group, range] : m_groups) {
            group->margin = group->border = group->padding = {};
            group->content = { columnX.front(), rowY[range.first], rowWidth,
                               rowY[range.second] - rowY[range.first] - m_spacingY };
        }
        return rowTop - m_table.content.y;
    }

private:
    struct Cell {
        LayoutBox* box;
        int row, column, rowSpan, columnSpan;
        float minWidth = 0, maxWidth = 0, naturalHeight = 0;
    };
    struct Row {
        LayoutBox* box; // null for rows implied by rowspan
    };

    static float sum(const std::vector<float>& v)
    {
        float total = 0;
        for (float x : v)
            total += x;
        return total;
    }

    float spacingTotal() const { return m_spacingX * static_cast<float>(m_columnMin.size() + 1); }

    static bool isRowGroup(const LayoutBox& b)
    {
        const std::string& d = prop(*b.style, "display");
        return !b.anonymous && (d == "table-row-group" || d == "table-header-group" || d == "table-footer-group");
    }
    static bool isRow(const LayoutBox& b) { return !b.anonymous && prop(*b.style, "display") == "table-row"; }
    static bool isCaption(const LayoutBox& b) { return !b.anonymous && prop(*b.style, "display") == "table-caption"; }

    static int spanAttribute(const LayoutBox& cell, std::string_view name)
    {
        const dom::Element* e = cell.element();
        const std::string* v = e ? e->getAttribute(name) : nullptr;
        int n = 1;
        if (v)
            std::from_chars(v->data(), v->data() + v->size(), n);
        return std::clamp(n, 1, 1000);
    }

    void addRow(LayoutBox& row)
    {
        int r = static_cast<int>(m_rows.size());
        m_rows.push_back({ &row });
        int column = 0;
        for (auto& child : row.children) {
            if (child->outOfFlow) {
                m_outOfFlow.push_back(child.get());
                continue;
            }
            while (occupied(r, column))
                ++column;
            Cell cell { child.get(), r, column, spanAttribute(*child, "rowspan"), spanAttribute(*child, "colspan") };
            for (int dr = 0; dr < cell.rowSpan; ++dr) {
                for (int dc = 0; dc < cell.columnSpan; ++dc)
                    m_taken.insert({ r + dr, column + dc });
            }
            m_cells.push_back(cell);
            column += cell.columnSpan;
        }
    }

    bool occupied(int r, int c) const { return m_taken.contains({ r, c }); }

    void collect()
    {
        for (auto& child : m_table.children) {
            LayoutBox& b = *child;
            if (b.outOfFlow) {
                m_outOfFlow.push_back(&b);
            } else if (isCaption(b)) {
                m_captions.push_back(&b);
            } else if (isRowGroup(b)) {
                size_t first = m_rows.size();
                for (auto& row : b.children) {
                    if (!row->outOfFlow)
                        addRow(*row);
                }
                m_groups.push_back({ &b, { first, m_rows.size() } });
            } else if (isRow(b)) {
                addRow(b);
            } else {
                // Anything else inside a table becomes a one-cell row.
                int r = static_cast<int>(m_rows.size());
                m_rows.push_back({ nullptr });
                m_cells.push_back({ &b, r, 0, 1, 1 });
            }
        }
        // rowspan may reach past the last row: add rows for it, clamp spans.
        int rows = static_cast<int>(m_rows.size());
        for (Cell& c : m_cells) {
            c.rowSpan = std::min(c.rowSpan, std::max(1, rows - c.row));
            m_columnCount = std::max(m_columnCount, c.column + c.columnSpan);
        }
        for (auto& [group, range] : m_groups)
            range.second = std::max(range.second, range.first);
    }

    void measure()
    {
        m_columnMin.assign(static_cast<size_t>(m_columnCount), 0);
        m_columnMax.assign(static_cast<size_t>(m_columnCount), 0);
        for (Cell& cell : m_cells) {
            LayoutBox& c = *cell.box;
            resolveEdges(c, 0, m_ctx);
            float edges = c.margin.left + c.margin.right + c.border.left + c.border.right + c.padding.left + c.padding.right;
            cell.minWidth = minContentWidth(c, m_ctx) + edges;
            cell.maxWidth = std::max(cell.minWidth, maxContentWidth(c, m_ctx) + edges);
            if (!c.anonymous) {
                // A fixed cell width is what the column wants (and needs).
                if (auto w = resolveLength(prop(*c.style, "width"), fontSizeOf(*c.style), std::nullopt, m_ctx.viewport)) {
                    float outer = *w + (prop(*c.style, "box-sizing") == "border-box" ? c.margin.left + c.margin.right : edges);
                    cell.minWidth = std::max(cell.minWidth, outer);
                    cell.maxWidth = cell.minWidth;
                }
            }
        }
        for (const Cell& cell : m_cells) {
            if (cell.columnSpan != 1)
                continue;
            auto i = static_cast<size_t>(cell.column);
            m_columnMin[i] = std::max(m_columnMin[i], cell.minWidth);
            m_columnMax[i] = std::max(m_columnMax[i], cell.maxWidth);
        }
        // Spanning cells: share any extra they need across their columns.
        for (const Cell& cell : m_cells) {
            if (cell.columnSpan < 2)
                continue;
            auto first = static_cast<size_t>(cell.column), last = first + static_cast<size_t>(cell.columnSpan);
            float spacing = m_spacingX * static_cast<float>(cell.columnSpan - 1);
            float minSum = spacing, maxSum = spacing;
            for (size_t i = first; i < last; ++i) {
                minSum += m_columnMin[i];
                maxSum += m_columnMax[i];
            }
            auto n = static_cast<float>(cell.columnSpan);
            for (size_t i = first; i < last; ++i) {
                if (cell.minWidth > minSum)
                    m_columnMin[i] += (cell.minWidth - minSum) / n;
                if (cell.maxWidth > maxSum)
                    m_columnMax[i] += (cell.maxWidth - maxSum) / n;
                m_columnMax[i] = std::max(m_columnMax[i], m_columnMin[i]);
            }
        }
    }

    // Column widths for a given table content width.
    std::vector<float> columnWidths(float width) const
    {
        float available = std::max(0.f, width - spacingTotal());
        float minSum = sum(m_columnMin), maxSum = sum(m_columnMax);
        std::vector<float> columns(m_columnMin.size());
        for (size_t i = 0; i < columns.size(); ++i) {
            if (available <= minSum) {
                columns[i] = m_columnMin[i];
            } else if (available <= maxSum) {
                // Between min and max: give each column a share of what it wants.
                float t = maxSum > minSum ? (available - minSum) / (maxSum - minSum) : 0;
                columns[i] = m_columnMin[i] + (m_columnMax[i] - m_columnMin[i]) * t;
            } else {
                // Wider than needed: share the extra in proportion to max widths.
                float extra = available - maxSum;
                columns[i] = m_columnMax[i] + (maxSum > 0 ? extra * m_columnMax[i] / maxSum : extra / static_cast<float>(columns.size()));
            }
        }
        return columns;
    }

    static bool hasPercentHeightChild(const LayoutBox& cell)
    {
        for (const auto& child : cell.children) {
            if (child->style && !child->anonymous) {
                const std::string& h = prop(*child->style, "height");
                if (h.find('%') != std::string::npos)
                    return true;
            }
        }
        return false;
    }

    void layoutCell(Cell& cell, float width, std::optional<float> contentHeight)
    {
        LayoutBox& c = *cell.box;
        float edges = c.margin.left + c.margin.right + c.border.left + c.border.right + c.padding.left + c.padding.right;
        BlockConstraints constraints;
        constraints.width = std::max(0.f, width - edges);
        constraints.height = contentHeight;
        constraints.positioned = m_positioned;
        layoutBlock(c, 0, c.margin.top, width, m_ctx, constraints);
    }

    LayoutBox& m_table;
    const Context& m_ctx;
    PositionedContext* m_positioned;
    float m_spacingX = 0, m_spacingY = 0;
    std::vector<LayoutBox*> m_captions;
    std::vector<Row> m_rows;
    std::vector<std::pair<LayoutBox*, std::pair<size_t, size_t>>> m_groups;
    std::vector<Cell> m_cells;
    std::vector<LayoutBox*> m_outOfFlow;
    std::set<std::pair<int, int>> m_taken;
    int m_columnCount = 0;
    std::vector<float> m_columnMin, m_columnMax;
};

std::unique_ptr<TableLayout> makeTableLayout(LayoutBox& box, const Context& ctx)
{
    return std::make_unique<TableLayout>(box, ctx, nullptr);
}

float tablePreferredWidth(TableLayout& table, float available, std::optional<float> specified)
{
    return table.preferredWidth(available, specified);
}

float layoutTable(TableLayout& table, float width, PositionedContext* positioned)
{
    table.setPositioned(positioned);
    return table.layout(width);
}

float tableIntrinsicWidth(LayoutBox& box, const Context& ctx, bool minimum)
{
    return TableLayout(box, ctx, nullptr).intrinsicWidth(minimum);
}

std::string formatRect(const Rect& r)
{
    char buffer[128];
    std::snprintf(buffer, sizeof buffer, "(%g, %g) %gx%g", std::round(r.x * 100) / 100, std::round(r.y * 100) / 100,
                  std::round(r.width * 100) / 100, std::round(r.height * 100) / 100);
    return buffer;
}

} // namespace

FontDescription fontFor(const css::ComputedStyle& style)
{
    return describeFont(style);
}

float letterSpacingOf(const css::ComputedStyle& style, const Viewport& viewport)
{
    const std::string& v = prop(style, "letter-spacing");
    return v.empty() || v == "normal" ? 0 : resolveLength(v, fontSizeOf(style), std::nullopt, viewport).value_or(0);
}

float wordSpacingOf(const css::ComputedStyle& style, const Viewport& viewport)
{
    const std::string& v = prop(style, "word-spacing");
    return v.empty() || v == "normal" ? 0 : resolveLength(v, fontSizeOf(style), std::nullopt, viewport).value_or(0);
}

std::string listMarkerText(std::string_view type, int n)
{
    auto alpha = [](int value, bool upper) {
        std::string out;
        while (value > 0) {
            --value;
            out.insert(out.begin(), static_cast<char>((upper ? 'A' : 'a') + value % 26));
            value /= 26;
        }
        return out;
    };
    auto roman = [](int value, bool upper) {
        static const std::pair<int, const char*> numerals[] = {
            { 1000, "m" }, { 900, "cm" }, { 500, "d" }, { 400, "cd" }, { 100, "c" }, { 90, "xc" },
            { 50, "l" }, { 40, "xl" }, { 10, "x" }, { 9, "ix" }, { 5, "v" }, { 4, "iv" }, { 1, "i" },
        };
        std::string out;
        for (auto [v, text] : numerals) {
            for (; value >= v; value -= v)
                out += text;
        }
        if (upper) {
            for (char& c : out)
                c = static_cast<char>(c - 32);
        }
        return out;
    };
    if (type == "none")
        return {};
    if (type == "disc")
        return "\xE2\x80\xA2"; // •
    if (type == "circle")
        return "\xE2\x97\xA6"; // ◦
    if (type == "square")
        return "\xE2\x96\xAA"; // ▪
    if (type == "lower-alpha" || type == "lower-latin")
        return alpha(n, false) + ".";
    if (type == "upper-alpha" || type == "upper-latin")
        return alpha(n, true) + ".";
    if (type == "lower-roman")
        return roman(n, false) + ".";
    if (type == "upper-roman")
        return roman(n, true) + ".";
    return std::to_string(n) + ".";
}

int listItemNumber(const dom::Element& item)
{
    int number = 1;
    const dom::Node* parent = item.parent();
    if (!parent)
        return number;
    if (parent->isElement()) {
        if (const std::string* start = static_cast<const dom::Element*>(parent)->getAttribute("start"))
            std::from_chars(start->data(), start->data() + start->size(), number);
    }
    for (const auto& sibling : parent->children()) {
        if (sibling.get() == &item)
            break;
        if (sibling->isElement() && static_cast<const dom::Element&>(*sibling).tagName() == "li")
            ++number;
    }
    return number;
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
