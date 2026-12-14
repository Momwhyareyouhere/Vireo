#include "talon/paint/DisplayList.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <sstream>

#include "talon/css/Length.h"
#include "talon/gfx/Path.h"
#include "talon/paint/Color.h"
#include "talon/svg/Svg.h"

namespace talon::paint {

using layout::LayoutBox;

namespace {

constexpr gfx::Color kBlack { 0, 0, 0, 255 };
constexpr gfx::Color kWhite { 255, 255, 255, 255 };

const std::string& prop(const css::ComputedStyle& style, std::string_view name)
{
    static const std::string empty;
    const std::string* value = style.get(name);
    return value ? *value : empty;
}

float fontSizeOf(const css::ComputedStyle& style)
{
    const std::string& v = prop(style, "font-size");
    float size = 16;
    std::from_chars(v.data(), v.data() + v.size(), size);
    return size;
}

// Splits on whitespace outside parentheses: "0 1px rgba(0, 0, 0, .2)" -> 3 words.
std::vector<std::string> words(std::string_view s)
{
    std::vector<std::string> out;
    std::string current;
    int depth = 0;
    for (char c : s) {
        if (c == '(')
            ++depth;
        else if (c == ')')
            --depth;
        if ((c == ' ' || c == '\t' || c == '\n') && depth == 0) {
            if (!current.empty())
                out.push_back(std::move(current));
            current.clear();
        } else {
            current += c;
        }
    }
    if (!current.empty())
        out.push_back(std::move(current));
    return out;
}

// "a, b(c, d), e" -> ["a", "b(c, d)", "e"]
std::vector<std::string> commaLayers(std::string_view s)
{
    std::vector<std::string> out;
    std::string current;
    int depth = 0;
    for (char c : s) {
        if (c == '(')
            ++depth;
        else if (c == ')')
            --depth;
        if (c == ',' && depth == 0) {
            out.push_back(current);
            current.clear();
        } else {
            current += c;
        }
    }
    out.push_back(current);
    return out;
}

std::optional<float> backgroundLength(std::string_view v, float base, float fontSize)
{
    float n = 0;
    auto [end, error] = std::from_chars(v.data(), v.data() + v.size(), n);
    if (error != std::errc())
        return std::nullopt;
    std::string_view unit(end, static_cast<size_t>(v.data() + v.size() - end));
    if (unit == "%")
        return base * n / 100;
    if (unit == "px" || (unit.empty() && n == 0))
        return n;
    if (unit == "em")
        return n * fontSize;
    if (unit == "rem")
        return n * 16;
    return std::nullopt;
}

// An inline <svg> element, drawn at whatever size it's displayed.
struct InlineSvg final : gfx::VectorSource {
    const css::StyledNode* node;
    gfx::Color color;
    InlineSvg(const css::StyledNode* n, gfx::Color c) : node(n), color(c) {}
    gfx::Image render(int width, int height) const override { return svg::render(*node, width, height, color); }
};

// The first line box inside `box`, searching depth-first.
const layout::LineBox* firstLine(const LayoutBox& box)
{
    for (const auto& child : box.children) {
        if (child->kind == LayoutBox::Kind::InlineRun) {
            if (!child->lines.empty())
                return &child->lines.front();
        } else if (auto line = firstLine(*child)) {
            return line;
        }
    }
    return nullptr;
}

class Builder {
public:
    Builder(DisplayList& list, layout::FontProvider& fonts, const layout::ImageSource* images, const ControlSource* controls)
        : m_list(list), m_fonts(fonts), m_images(images), m_controls(controls) {}

    void paintRoot(const LayoutBox& root)
    {
        // The root's (or else body's) background covers the whole canvas.
        const LayoutBox* body = nullptr;
        for (const auto& child : root.children) {
            if (child->element() && child->element()->tagName() == "body")
                body = child.get();
        }
        auto background = parseColor(prop(*root.style, "background-color"));
        m_skipBackground = &root;
        if ((!background || background->a == 0) && body) {
            background = parseColor(prop(*body->style, "background-color"));
            m_skipBackground = body;
        }
        m_list.background = background && background->a > 0 ? *background : kWhite;
        if (m_list.background.a < 255) // the canvas has no transparency
            m_list.background = { blendOverWhite(m_list.background.r, m_list.background.a),
                                   blendOverWhite(m_list.background.g, m_list.background.a),
                                   blendOverWhite(m_list.background.b, m_list.background.a), 255 };

        Rect margin = root.marginBox();
        m_list.width = margin.width;
        m_list.height = margin.bottom();
        paintBox(root);
        paintPositioned();
    }

private:
    using Rect = layout::Rect;

    // Positioned boxes paint above the normal flow, lowest z-index first.
    // A box with a z-index is a stacking context: its own positioned
    // descendants paint right after it, inside it, not among its siblings.
    void paintPositioned(int depth = 0)
    {
        while (!m_deferred.empty()) {
            auto batch = std::move(m_deferred);
            m_deferred.clear();
            std::stable_sort(batch.begin(), batch.end(), [](const Deferred& a, const Deferred& b) { return a.zIndex < b.zIndex; });
            for (const Deferred& d : batch) {
                bool context = d.stackingContext && depth < 64;
                std::vector<Deferred> outer;
                if (context)
                    outer = std::exchange(m_deferred, {});
                m_opacity = d.opacity;
                m_inFixed = d.fixed;
                for (const Rect& clip : d.clips)
                    pushClip(clip);
                m_painting = d.box;
                m_containerBottom = d.containerBottom;
                paintBox(*d.box);
                for (size_t i = 0; i < d.clips.size(); ++i)
                    popClip();
                if (context) {
                    paintPositioned(depth + 1); // what it contains
                    m_deferred = std::move(outer);
                }
            }
        }
    }

    static uint8_t blendOverWhite(uint8_t c, uint8_t a) { return static_cast<uint8_t>((c * a + 255 * (255 - a)) / 255); }

    void push(DisplayItem item)
    {
        item.fixed = m_inFixed;
        item.sticky = m_sticky;
        m_list.items.push_back(std::move(item));
    }

    void pushClip(const Rect& r)
    {
        DisplayItem item;
        item.kind = DisplayItem::Kind::PushClip;
        item.x = r.x;
        item.y = r.y;
        item.width = r.width;
        item.height = r.height;
        push(std::move(item));
        m_clips.push_back(r);
    }

    void popClip()
    {
        DisplayItem item;
        item.kind = DisplayItem::Kind::PopClip;
        push(std::move(item));
        m_clips.pop_back();
    }

    gfx::Color faded(gfx::Color c) const
    {
        c.a = static_cast<uint8_t>(std::lround(static_cast<float>(c.a) * m_opacity));
        return c;
    }

    using Radii = std::array<float, 8>;

    float lengthOf(const css::ComputedStyle& s, std::string_view value, float base) const
    {
        css::LengthContext context;
        context.fontSize = fontSizeOf(s);
        context.percentBase = base;
        return std::max(0.f, css::resolveLength(value, context).value_or(0));
    }

    // The box's corner radii for rect `r`, scaled down if they overlap
    // (CSS Backgrounds 3, 5.5). nullopt if all corners are square.
    std::optional<Radii> cornerRadii(const css::ComputedStyle& s, const Rect& r) const
    {
        static const char* names[] = { "border-top-left-radius", "border-top-right-radius", "border-bottom-right-radius", "border-bottom-left-radius" };
        Radii radii {};
        bool any = false;
        for (int i = 0; i < 4; ++i) {
            const std::string& v = prop(s, names[i]);
            if (v.empty())
                continue;
            auto parts = words(v);
            if (parts.empty())
                continue;
            float x = lengthOf(s, parts[0], r.width);
            float y = parts.size() > 1 ? lengthOf(s, parts[1], r.height) : (parts[0].ends_with('%') ? lengthOf(s, parts[0], r.height) : x);
            radii[static_cast<size_t>(2 * i)] = x;
            radii[static_cast<size_t>(2 * i + 1)] = y;
            any = any || (x > 0 && y > 0);
        }
        if (!any)
            return std::nullopt;
        float f = 1;
        auto limit = [&](float side, float a, float b) {
            if (a + b > side && a + b > 0)
                f = std::min(f, side / (a + b));
        };
        limit(r.width, radii[0], radii[2]);
        limit(r.width, radii[6], radii[4]);
        limit(r.height, radii[1], radii[7]);
        limit(r.height, radii[3], radii[5]);
        for (float& v : radii)
            v *= f;
        return radii;
    }

    // Radii for the padding box: the outer ones minus the border widths.
    static Radii innerRadii(const Radii& r, const layout::Edges& b)
    {
        return { std::max(0.f, r[0] - b.left), std::max(0.f, r[1] - b.top), std::max(0.f, r[2] - b.right), std::max(0.f, r[3] - b.top),
                 std::max(0.f, r[4] - b.right), std::max(0.f, r[5] - b.bottom), std::max(0.f, r[6] - b.left), std::max(0.f, r[7] - b.bottom) };
    }

    void addRoundRect(const Rect& r, const Radii& radii, gfx::Color color)
    {
        color = faded(color);
        if (color.a == 0 || r.width <= 0 || r.height <= 0)
            return;
        DisplayItem item;
        item.kind = DisplayItem::Kind::RoundRect;
        item.x = r.x;
        item.y = r.y;
        item.width = r.width;
        item.height = r.height;
        item.radii = radii;
        item.color = color;
        push(std::move(item));
    }

    // box-shadow: offset-x offset-y [blur [spread]] [color] [inset], comma-separated
    void paintShadows(const LayoutBox& box, const Rect& border, const std::optional<Radii>& radii, gfx::Color currentColor)
    {
        const css::ComputedStyle& s = *box.style;
        const std::string& value = prop(s, "box-shadow");
        if (value.empty() || value == "none")
            return;
        auto layers = commaLayers(value);
        for (auto it = layers.rbegin(); it != layers.rend(); ++it) { // the first shadow is on top
            std::vector<float> lengths;
            std::optional<gfx::Color> color;
            bool inset = false;
            for (const std::string& token : words(*it)) {
                css::LengthContext context;
                context.fontSize = fontSizeOf(s);
                if (token == "inset")
                    inset = true;
                else if (auto length = css::resolveLength(token, context); length && lengths.size() < 4)
                    lengths.push_back(*length);
                else if (auto c = parseColor(token, currentColor))
                    color = c;
            }
            if (inset || lengths.size() < 2)
                continue; // inset shadows aren't drawn yet
            float blur = lengths.size() > 2 ? std::max(0.f, lengths[2]) : 0;
            float spread = lengths.size() > 3 ? lengths[3] : 0;
            DisplayItem item;
            item.kind = DisplayItem::Kind::Shadow;
            item.x = border.x + lengths[0] - spread;
            item.y = border.y + lengths[1] - spread;
            item.width = border.width + 2 * spread;
            item.height = border.height + 2 * spread;
            if (item.width <= 0 || item.height <= 0)
                continue;
            if (radii) {
                for (size_t i = 0; i < 8; ++i)
                    item.radii[i] = (*radii)[i] > 0 ? std::max(0.f, (*radii)[i] + spread) : 0;
            }
            item.blur = blur;
            item.color = faded(color.value_or(gfx::Color { 0, 0, 0, 255 }));
            if (item.color.a > 0)
                push(std::move(item));
        }
    }

    void addRect(float x, float y, float w, float h, gfx::Color color)
    {
        color = faded(color);
        if (color.a == 0 || w <= 0 || h <= 0)
            return;
        DisplayItem item;
        item.kind = DisplayItem::Kind::Rect;
        item.x = x;
        item.y = y;
        item.width = w;
        item.height = h;
        item.color = color;
        push(std::move(item));
    }

    void paintBox(const LayoutBox& box)
    {
        if (box.kind == LayoutBox::Kind::InlineRun) {
            paintLines(box);
            return;
        }
        if (box.anonymous) {
            for (const auto& child : box.children)
                paintBox(*child);
            return;
        }

        const css::ComputedStyle& s = *box.style;

        // Positioned boxes are painted later, on top (see paintRoot).
        const std::string& position = prop(s, "position");
        bool positioned = !position.empty() && position != "static";
        if (positioned && &box != m_painting) {
            const std::string& z = prop(s, "z-index");
            Deferred d { &box, zIndex(s), m_opacity, m_inFixed || box.fixed, {}, m_containerBottom, !z.empty() && z != "auto" };
            // In-flow (relative/sticky) boxes stay inside their ancestors' clips;
            // absolute ones usually escape them, so drop those clips.
            if (position == "relative" || position == "sticky")
                d.clips = m_clips;
            m_deferred.push_back(std::move(d));
            return;
        }
        if (&box == m_painting)
            m_painting = nullptr;
        bool savedFixed = m_inFixed;
        if (box.fixed)
            m_inFixed = true;
        int savedSticky = m_sticky;
        if (position == "sticky") {
            css::LengthContext context;
            context.fontSize = fontSizeOf(s);
            if (auto top = css::resolveLength(prop(s, "top"), context)) {
                Rect margin = box.marginBox();
                m_list.sticky.push_back({ *top, margin.y, margin.height, m_containerBottom });
                m_sticky = static_cast<int>(m_list.sticky.size()) - 1;
            }
        }

        const std::string& visibility = prop(s, "visibility");
        bool visible = visibility != "hidden" && visibility != "collapse";
        gfx::Color color = parseColor(prop(s, "color")).value_or(kBlack);

        float savedOpacity = m_opacity;
        if (const std::string* opacity = s.get("opacity")) {
            float value = 1;
            auto [end, error] = std::from_chars(opacity->data(), opacity->data() + opacity->size(), value);
            if (error == std::errc() && end != opacity->data() + opacity->size() && *end == '%')
                value /= 100;
            m_opacity *= std::clamp(value, 0.f, 1.f);
        }
        if (m_opacity <= 0.01f) {
            m_opacity = savedOpacity;
            m_inFixed = savedFixed;
            m_sticky = savedSticky;
            return;
        }

        if (visible) {
            Rect border = box.borderBox();
            auto radii = cornerRadii(s, border);
            paintShadows(box, border, radii, color);
            // CSS mask icons are a colored box cut into a shape; without mask
            // support, a solid square is worse than nothing.
            auto masked = [&](std::string_view name) {
                const std::string& v = prop(s, name);
                return !v.empty() && v != "none";
            };
            bool hasMask = masked("mask-image") || masked("-webkit-mask-image") || masked("mask") || masked("-webkit-mask");
            if (&box != m_skipBackground && !hasMask) {
                if (auto background = parseColor(prop(s, "background-color"), color)) {
                    if (radii)
                        addRoundRect(border, *radii, *background);
                    else
                        addRect(border.x, border.y, border.width, border.height, *background);
                }
                if (m_images) {
                    if (auto image = m_images->backgroundImage(prop(s, "background-image")))
                        paintBackgroundImage(box, std::move(image), radii);
                }
            }
            auto sideColor = [&](std::string_view side) {
                return parseColor(prop(s, "border-" + std::string(side) + "-color"), color).value_or(color);
            };
            bool anyBorder = box.border.top > 0 || box.border.right > 0 || box.border.bottom > 0 || box.border.left > 0;
            if (radii && anyBorder) {
                // A rounded border: the ring between the border and padding boxes.
                DisplayItem ring;
                ring.kind = DisplayItem::Kind::RoundBorder;
                ring.x = border.x;
                ring.y = border.y;
                ring.width = border.width;
                ring.height = border.height;
                ring.radii = *radii;
                Rect inner = box.paddingBox();
                ring.innerX = inner.x;
                ring.innerY = inner.y;
                ring.innerWidth = inner.width;
                ring.innerHeight = inner.height;
                ring.innerRadii = innerRadii(*radii, box.border);
                ring.color = faded(sideColor(box.border.top > 0 ? "top" : box.border.left > 0 ? "left" : box.border.bottom > 0 ? "bottom" : "right"));
                if (ring.color.a > 0)
                    push(std::move(ring));
            } else {
                addRect(border.x, border.y, border.width, box.border.top, sideColor("top"));
                addRect(border.x, border.bottom() - box.border.bottom, border.width, box.border.bottom, sideColor("bottom"));
                addRect(border.x, border.y, box.border.left, border.height, sideColor("left"));
                addRect(border.right() - box.border.right, border.y, box.border.right, border.height, sideColor("right"));
            }

            if (box.replaced && box.element() && m_controls) {
                const std::string& tag = box.element()->tagName();
                if (tag == "input" || tag == "textarea" || tag == "select")
                    paintControl(box, color);
            }
            bool isSvg = box.replaced && box.element() && box.element()->tagName() == "svg";
            if (isSvg && box.styled && box.content.width >= 1 && box.content.height >= 1) {
                auto image = std::make_shared<gfx::Image>();
                image->width = static_cast<int>(std::lround(box.content.width));
                image->height = static_cast<int>(std::lround(box.content.height));
                image->vector = std::make_shared<InlineSvg>(box.styled, color);
                Rect c = box.content;
                addImage(std::move(image), c.x, c.y, c.width, c.height, false, false, c);
            }
            bool isImg = box.replaced && box.element() && box.element()->tagName() == "img";
            auto image = isImg && m_images ? m_images->image(*box.element()) : nullptr;
            if (image && box.content.width > 0 && box.content.height > 0) {
                Rect c = box.content;
                addImage(std::move(image), c.x, c.y, c.width, c.height, false, false, c, radii ? std::optional<Radii>(innerRadii(*radii, box.border)) : std::nullopt, box.paddingBox());
            } else if (isImg && box.content.width > 0 && box.content.height > 0) {
                // Not loaded (or not decodable): outline where it would go.
                gfx::Color placeholder { 0, 0, 0, 40 };
                Rect c = box.content;
                addRect(c.x, c.y, c.width, 1, placeholder);
                addRect(c.x, c.bottom() - 1, c.width, 1, placeholder);
                addRect(c.x, c.y, 1, c.height, placeholder);
                addRect(c.right() - 1, c.y, 1, c.height, placeholder);
            }

            if (prop(s, "display") == "list-item")
                paintMarker(box, color);
        }

        // overflow other than visible clips the content to the padding box.
        bool clips = false;
        for (std::string_view name : { "overflow", "overflow-x", "overflow-y" }) {
            const std::string& v = prop(s, name);
            clips = clips || v == "hidden" || v == "clip" || v == "auto" || v == "scroll";
        }
        std::optional<Radii> clipRadii = clips ? cornerRadii(s, box.borderBox()) : std::nullopt;
        if (clips)
            pushClip(box.paddingBox());
        if (clipRadii)
            m_roundClips.push_back({ box.paddingBox(), innerRadii(*clipRadii, box.border) });
        float savedContainerBottom = m_containerBottom;
        m_containerBottom = box.content.bottom();
        for (const auto& child : box.children)
            paintBox(*child);
        m_containerBottom = savedContainerBottom;
        if (clipRadii)
            m_roundClips.pop_back();
        if (clips)
            popClip();
        m_opacity = savedOpacity;
        m_inFixed = savedFixed;
        m_sticky = savedSticky;
    }

    static int zIndex(const css::ComputedStyle& s)
    {
        const std::string& v = prop(s, "z-index");
        int z = 0;
        if (!v.empty() && v != "auto")
            std::from_chars(v.data() + (v[0] == '+' ? 1 : 0), v.data() + v.size(), z);
        return z;
    }

    void addImage(std::shared_ptr<const gfx::Image> image, float x, float y, float w, float h, bool repeatX, bool repeatY, const Rect& clip,
                  std::optional<Radii> radii = std::nullopt, Rect maskRect = {})
    {
        // Inside a rounded overflow: hidden box, images take its rounding.
        if (!radii && !m_roundClips.empty()) {
            radii = m_roundClips.back().radii;
            maskRect = m_roundClips.back().rect;
        }
        if (w < 0.5f || h < 0.5f || m_opacity < 0.5f) // partial opacity on images isn't supported yet
            return;
        DisplayItem item;
        item.kind = DisplayItem::Kind::Image;
        item.image = std::move(image);
        item.x = x;
        item.y = y;
        item.tileWidth = w;
        item.tileHeight = h;
        item.repeatX = repeatX;
        item.repeatY = repeatY;
        item.clipX = clip.x;
        item.clipY = clip.y;
        item.clipWidth = clip.width;
        item.clipHeight = clip.height;
        if (radii) {
            item.rounded = true;
            item.radii = *radii;
            item.maskX = maskRect.x;
            item.maskY = maskRect.y;
            item.maskWidth = maskRect.width;
            item.maskHeight = maskRect.height;
        }
        push(std::move(item));
    }

    void paintBackgroundImage(const LayoutBox& box, std::shared_ptr<const gfx::Image> image, const std::optional<Radii>& radii)
    {
        const css::ComputedStyle& s = *box.style;
        float fs = fontSizeOf(s);
        Rect area = box.paddingBox();
        // Gradients have no natural size: they fill the area.
        auto iw = image->width > 0 ? static_cast<float>(image->width) : area.width;
        auto ih = image->height > 0 ? static_cast<float>(image->height) : area.height;
        if (iw <= 0 || ih <= 0)
            return;

        // background-size
        float tw = iw, th = ih;
        std::string size = prop(s, "background-size");
        auto sizeParts = words(size);
        if (size == "cover" || size == "contain") {
            float scale = size == "cover" ? std::max(area.width / iw, area.height / ih) : std::min(area.width / iw, area.height / ih);
            tw = iw * scale;
            th = ih * scale;
        } else if (!sizeParts.empty()) {
            auto w = sizeParts[0] != "auto" ? backgroundLength(sizeParts[0], area.width, fs) : std::nullopt;
            auto h = sizeParts.size() > 1 && sizeParts[1] != "auto" ? backgroundLength(sizeParts[1], area.height, fs) : std::nullopt;
            if (w && h) {
                tw = *w;
                th = *h;
            } else if (w) {
                tw = *w;
                th = ih * *w / iw;
            } else if (h) {
                th = *h;
                tw = iw * *h / ih;
            }
        }
        if (tw < 0.5f || th < 0.5f)
            return;

        // background-position: keywords, percentages or lengths
        std::string px = "0%", py = "0%";
        bool xSet = false, ySet = false;
        auto parts = words(prop(s, "background-position"));
        for (size_t i = 0; i < parts.size() && i < 2; ++i) {
            const std::string& p = parts[i];
            if (p == "left" || p == "right") {
                px = p == "left" ? "0%" : "100%";
                xSet = true;
            } else if (p == "top" || p == "bottom") {
                py = p == "top" ? "0%" : "100%";
                ySet = true;
            } else if (p == "center") {
                if (!xSet && (i == 0 || ySet)) {
                    px = "50%";
                    xSet = true;
                } else {
                    py = "50%";
                    ySet = true;
                }
            } else if (!xSet) {
                px = p;
                xSet = true;
            } else {
                py = p;
                ySet = true;
            }
        }
        if (parts.size() == 1 && parts[0] == "center")
            py = "50%";
        float x = area.x + backgroundLength(px, area.width - tw, fs).value_or(0);
        float y = area.y + backgroundLength(py, area.height - th, fs).value_or(0);

        // background-repeat
        auto repeat = words(prop(s, "background-repeat"));
        bool repeatX = true, repeatY = true;
        if (repeat.size() == 1) {
            repeatX = repeat[0] == "repeat" || repeat[0] == "repeat-x" || repeat[0] == "space" || repeat[0] == "round";
            repeatY = repeat[0] == "repeat" || repeat[0] == "repeat-y" || repeat[0] == "space" || repeat[0] == "round";
        } else if (repeat.size() >= 2) {
            repeatX = repeat[0] != "no-repeat";
            repeatY = repeat[1] != "no-repeat";
        }
        addImage(std::move(image), x, y, tw, th, repeatX, repeatY, box.borderBox(), radii, box.borderBox());
    }

    void addLine(float x1, float y1, float x2, float y2, float thickness, gfx::Color color)
    {
        DisplayItem item;
        item.kind = DisplayItem::Kind::Line;
        item.x = x1;
        item.y = y1;
        item.x2 = x2;
        item.y2 = y2;
        item.width = thickness;
        item.color = faded(color);
        push(std::move(item));
    }

    void addText(std::string text, float x, float baseline, const layout::Font& font, gfx::Color color)
    {
        DisplayItem item;
        item.kind = DisplayItem::Kind::Text;
        item.text = std::move(text);
        item.font = &font;
        item.x = x;
        item.baseline = baseline;
        item.y = baseline - font.ascent();
        item.width = font.measure(item.text);
        item.height = font.ascent() + font.descent();
        item.color = faded(color);
        push(std::move(item));
    }

    // The inside of a form control: its text, caret, check mark or arrow.
    void paintControl(const LayoutBox& box, gfx::Color color)
    {
        const dom::Element& e = *box.element();
        auto view = m_controls->view(e);
        if (!view)
            return;
        const std::string& tag = e.tagName();
        std::string type;
        if (const std::string* t = e.getAttribute("type")) {
            for (char c : *t)
                type += static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
        }
        Rect c = box.content;
        constexpr gfx::Color kAccent { 0, 117, 255, 255 };
        if (view->focused || m_controls->isFocused(e)) {
            // Focus ring, like browsers draw around the active control.
            Rect b = box.borderBox();
            gfx::Color ring { 16, 104, 230, 255 };
            addRect(b.x - 2, b.y - 2, b.width + 4, 2, ring);
            addRect(b.x - 2, b.bottom(), b.width + 4, 2, ring);
            addRect(b.x - 2, b.y, 2, b.height, ring);
            addRect(b.right(), b.y, 2, b.height, ring);
        }
        constexpr gfx::Color kOutline { 118, 118, 118, 255 };
        constexpr gfx::Color kPlaceholder { 117, 117, 117, 255 };

        if (tag == "input" && (type == "checkbox" || type == "radio")) {
            float size = std::min(c.width, c.height);
            float x = c.x + (c.width - size) / 2, y = c.y + (c.height - size) / 2;
            if (type == "radio") {
                DisplayItem disc;
                disc.kind = DisplayItem::Kind::Disc;
                disc.x = x + size / 2;
                disc.y = y + size / 2;
                disc.width = size / 2;
                disc.color = faded(view->checked ? kAccent : gfx::Color { 255, 255, 255, 255 });
                push(disc);
                DisplayItem ring = disc;
                ring.kind = DisplayItem::Kind::Circle;
                ring.width = size / 2 - 0.5f;
                ring.height = 1;
                ring.color = faded(view->checked ? kAccent : kOutline);
                push(ring);
                if (view->checked) {
                    DisplayItem dot = disc;
                    dot.width = size * 0.2f;
                    dot.color = faded({ 255, 255, 255, 255 });
                    push(dot);
                }
            } else {
                gfx::Color edge = view->checked ? kAccent : kOutline;
                addRect(x, y, size, size, edge);
                if (!view->checked)
                    addRect(x + 1, y + 1, size - 2, size - 2, { 255, 255, 255, 255 });
                else {
                    addLine(x + size * 0.22f, y + size * 0.52f, x + size * 0.42f, y + size * 0.72f, 1.8f, { 255, 255, 255, 255 });
                    addLine(x + size * 0.42f, y + size * 0.72f, x + size * 0.78f, y + size * 0.3f, 1.8f, { 255, 255, 255, 255 });
                }
            }
            return;
        }

        const layout::Font& font = m_fonts.font(layout::fontFor(*box.style));
        gfx::Color textColor = view->placeholder ? kPlaceholder : color;
        pushClip(c);
        if (tag == "textarea") {
            float lineHeight = font.lineSpacing();
            size_t start = 0;
            float y = c.y;
            while (true) {
                size_t newline = view->text.find('\n', start);
                std::string line = view->text.substr(start, newline == std::string::npos ? std::string::npos : newline - start);
                addText(line, c.x, y + font.ascent(), font, textColor);
                if (view->focused && view->caret >= start && view->caret <= start + line.size())
                    addRect(c.x + font.measure(std::string_view(line).substr(0, view->caret - start)), y, 1, lineHeight, color);
                if (newline == std::string::npos)
                    break;
                start = newline + 1;
                y += lineHeight;
            }
        } else {
            bool isButton = tag == "input" && (type == "submit" || type == "button" || type == "reset" || type == "file");
            float available = c.width - (tag == "select" ? 16 : 0);
            float textWidth = font.measure(view->text);
            float caretX = view->focused ? font.measure(std::string_view(view->text).substr(0, view->caret)) : 0;
            float shift = std::max(0.f, caretX - available + 1); // keep the caret in view
            float x = isButton ? c.x + (c.width - textWidth) / 2 : c.x - shift;
            float baseline = c.y + (c.height - (font.ascent() + font.descent())) / 2 + font.ascent();
            addText(view->text, x, baseline, font, textColor);
            if (view->focused)
                addRect(c.x - shift + caretX, baseline - font.ascent(), 1, font.ascent() + font.descent(), color);
            if (tag == "select") {
                float ax = c.right() - 8, ay = c.y + c.height / 2;
                addLine(ax - 4, ay - 2, ax, ay + 2, 1.5f, color);
                addLine(ax, ay + 2, ax + 4, ay - 2, 1.5f, color);
            }
        }
        popClip();
    }

    void paintMarker(const LayoutBox& box, gfx::Color color)
    {
        std::string type = prop(*box.style, "list-style-type");
        if (type.empty())
            type = "disc";
        if (type == "none" || prop(*box.style, "list-style-position") == "inside")
            return; // inside markers are laid out as text

        const layout::Font& font = m_fonts.font(layout::fontFor(*box.style));
        float fs = fontSizeOf(*box.style);
        const layout::LineBox* line = firstLine(box);
        float baseline = line && !line->fragments.empty() ? line->fragments.front().baseline : box.content.y + font.ascent();

        if (type == "disc" || type == "circle" || type == "square") {
            float radius = std::max(2.f, fs * 0.18f);
            float cx = box.content.x - fs * 0.75f;
            float cy = baseline - fs * 0.3f;
            DisplayItem item;
            item.x = cx;
            item.y = cy;
            item.width = radius;
            item.height = 1;
            item.color = faded(color);
            if (type == "square") {
                addRect(cx - radius, cy - radius, radius * 2, radius * 2, color);
                return;
            }
            item.kind = type == "disc" ? DisplayItem::Kind::Disc : DisplayItem::Kind::Circle;
            push(std::move(item));
            return;
        }

        int n = box.element() ? layout::listItemNumber(*box.element()) : 1;
        std::string label = layout::listMarkerText(type, n);

        DisplayItem item;
        item.kind = DisplayItem::Kind::Text;
        item.text = label;
        item.font = &font;
        item.x = box.content.x - font.measure(label) - fs * 0.4f;
        item.baseline = baseline;
        item.y = baseline - font.ascent();
        item.color = faded(color);
        push(std::move(item));
    }

    void paintLines(const LayoutBox& run)
    {
        // text-overflow: ellipsis on a clipping container cuts lines with "…".
        const css::ComputedStyle& container = *run.style;
        bool clips = false;
        for (std::string_view name : { "overflow", "overflow-x" }) {
            const std::string& v = prop(container, name);
            clips = clips || v == "hidden" || v == "clip" || v == "auto" || v == "scroll";
        }
        bool ellipsis = clips && prop(container, "text-overflow") == "ellipsis";
        float clipRight = run.content.right();

        for (const auto& line : run.lines) {
            bool cut = false;
            for (const auto& f : line.fragments) {
                if (cut)
                    break;
                if (f.box) {
                    paintBox(*f.box);
                    continue;
                }
                const css::ComputedStyle& s = *f.style;
                const std::string& visibility = prop(s, "visibility");
                if (visibility == "hidden" || visibility == "collapse")
                    continue;
                gfx::Color color = parseColor(prop(s, "color")).value_or(kBlack);

                DisplayItem item;
                item.kind = DisplayItem::Kind::Text;
                item.x = f.rect.x;
                item.y = f.rect.y;
                item.width = f.rect.width;
                item.height = f.rect.height;
                item.baseline = f.baseline;
                item.text = f.text;
                item.font = f.font;
                item.color = faded(color);
                item.letterSpacing = layout::letterSpacingOf(s);
                item.wordSpacing = layout::wordSpacingOf(s);
                if (item.color.a == 0)
                    continue;
                if (ellipsis && f.font && f.rect.right() > clipRight + 0.5f) {
                    const std::string kEllipsis = "\xE2\x80\xA6"; // …
                    float available = clipRight - f.rect.x - f.font->measure(kEllipsis);
                    std::string text = f.text;
                    while (!text.empty() && f.font->measure(text) > available) {
                        text.pop_back();
                        while (!text.empty() && (static_cast<unsigned char>(text.back()) & 0xC0) == 0x80)
                            text.pop_back();
                        if (!text.empty() && static_cast<unsigned char>(text.back()) >= 0xC0)
                            text.pop_back();
                    }
                    item.text = text + kEllipsis;
                    item.width = f.font->measure(item.text);
                    cut = true;
                }
                push(std::move(item));

                std::string decoration = prop(s, "text-decoration") + " " + prop(s, "text-decoration-line");
                if (decoration.find("none") != std::string::npos && decoration.find("underline") == std::string::npos)
                    continue;
                float fs = fontSizeOf(s);
                float thickness = std::max(1.f, std::round(fs / 14));
                if (decoration.find("underline") != std::string::npos)
                    addRect(f.rect.x, f.baseline + std::max(1.f, std::round(fs * 0.1f)), f.rect.width, thickness, color);
                if (decoration.find("line-through") != std::string::npos)
                    addRect(f.rect.x, f.baseline - std::round(fs * 0.3f), f.rect.width, thickness, color);
                if (decoration.find("overline") != std::string::npos && f.font)
                    addRect(f.rect.x, f.baseline - f.font->ascent(), f.rect.width, thickness, color);
            }
        }
    }

    DisplayList& m_list;
    layout::FontProvider& m_fonts;
    const layout::ImageSource* m_images = nullptr;
    const ControlSource* m_controls = nullptr;
    const LayoutBox* m_skipBackground = nullptr;
    float m_opacity = 1;

    struct Deferred {
        const LayoutBox* box;
        int zIndex;
        float opacity;
        bool fixed;
        std::vector<Rect> clips;
        float containerBottom = 0;
        bool stackingContext = false; // has a z-index
    };
    std::vector<Deferred> m_deferred;
    const LayoutBox* m_painting = nullptr; // the deferred box being painted now
    struct RoundClip {
        Rect rect;
        Radii radii;
    };
    std::vector<RoundClip> m_roundClips; // rounded overflow: hidden boxes we're inside
    bool m_inFixed = false;
    int m_sticky = -1;
    float m_containerBottom = 1e9f;
    std::vector<Rect> m_clips;
};

} // namespace

DisplayList buildDisplayList(const layout::LayoutBox& root, layout::FontProvider& fonts, const layout::ImageSource* images,
                             const ControlSource* controls)
{
    DisplayList list;
    Builder(list, fonts, images, controls).paintRoot(root);
    return list;
}

namespace {

void drawImageItem(const DisplayItem& item, gfx::Canvas& canvas, float offsetX, float offsetY)
{
    if (!item.image)
        return;
    int tw = std::max(1, static_cast<int>(std::lround(item.tileWidth)));
    int th = std::max(1, static_cast<int>(std::lround(item.tileHeight)));
    if (!item.scaled || item.scaled->width != tw || item.scaled->height != th) {
        auto scaled = std::make_shared<gfx::Image>(item.image->vector ? item.image->vector->render(tw, th) : gfx::scaleImage(*item.image, tw, th));
        // One tile covering the whole box (a gradient, or no-repeat) can be rounded.
        bool singleTile = (!item.repeatX || static_cast<float>(tw) >= item.clipWidth - 0.5f)
            && (!item.repeatY || static_cast<float>(th) >= item.clipHeight - 0.5f);
        if (item.rounded && singleTile) {
            // Round the corners off: multiply alpha by the rounded mask's coverage.
            gfx::Canvas mask(tw, th);
            mask.enableAlpha();
            mask.clear({ 0, 0, 0, 0 });
            auto path = gfx::Path::roundedRect(item.maskX - item.x, item.maskY - item.y, item.maskWidth, item.maskHeight, item.radii);
            gfx::fillPolygons(mask, path.flatten({}), gfx::FillRule::NonZero, { 255, 255, 255, 255 });
            for (size_t i = 0; i < scaled->pixels.size(); ++i) {
                uint32_t p = scaled->pixels[i];
                uint32_t coverage = mask.pixels()[i] >> 24;
                uint32_t alpha = ((p >> 24) * coverage + 127) / 255;
                scaled->pixels[i] = (alpha << 24) | (p & 0xFFFFFF);
            }
        }
        item.scaled = std::move(scaled);
    }

    int savedX0 = canvas.clipLeft(), savedY0 = canvas.clipTop(), savedX1 = canvas.clipRight(), savedY1 = canvas.clipBottom();
    int x0 = std::max(savedX0, static_cast<int>(std::floor(item.clipX + offsetX)));
    int y0 = std::max(savedY0, static_cast<int>(std::floor(item.clipY + offsetY)));
    int x1 = std::min(savedX1, static_cast<int>(std::ceil(item.clipX + item.clipWidth + offsetX)));
    int y1 = std::min(savedY1, static_cast<int>(std::ceil(item.clipY + item.clipHeight + offsetY)));
    if (x0 >= x1 || y0 >= y1)
        return;
    canvas.setClip(x0, y0, x1 - x0, y1 - y0);

    // A tile as big as the box (a gradient) isn't repeated: at fractional
    // positions a repeat would show a sliver of the next tile at the edge.
    bool repeatX = item.repeatX && static_cast<float>(tw) < item.clipWidth - 1;
    bool repeatY = item.repeatY && static_cast<float>(th) < item.clipHeight - 1;
    float startX = item.x + offsetX, startY = item.y + offsetY;
    if (repeatX && startX > static_cast<float>(x0))
        startX -= std::ceil((startX - static_cast<float>(x0)) / static_cast<float>(tw)) * static_cast<float>(tw);
    if (repeatY && startY > static_cast<float>(y0))
        startY -= std::ceil((startY - static_cast<float>(y0)) / static_cast<float>(th)) * static_cast<float>(th);
    if (repeatX && startX + static_cast<float>(tw) < static_cast<float>(x0))
        startX += std::floor((static_cast<float>(x0) - startX) / static_cast<float>(tw)) * static_cast<float>(tw);
    if (repeatY && startY + static_cast<float>(th) < static_cast<float>(y0))
        startY += std::floor((static_cast<float>(y0) - startY) / static_cast<float>(th)) * static_cast<float>(th);

    for (float y = startY; y < static_cast<float>(y1); y += static_cast<float>(th)) {
        for (float x = startX; x < static_cast<float>(x1); x += static_cast<float>(tw)) {
            canvas.drawImage(*item.scaled, static_cast<int>(std::lround(x)), static_cast<int>(std::lround(y)));
            if (!repeatX)
                break;
        }
        if (!repeatY)
            break;
    }
    canvas.setClip(savedX0, savedY0, savedX1 - savedX0, savedY1 - savedY0);
}

// Three box blurs of radius r approximate a Gaussian blur.
void boxBlur(std::vector<float>& data, int width, int height, int r)
{
    std::vector<float> line(static_cast<size_t>(std::max(width, height)));
    auto pass = [&](int count, int length, auto index) {
        for (int c = 0; c < count; ++c) {
            float sum = 0;
            auto scale = 1.f / static_cast<float>(2 * r + 1);
            for (int i = -r; i <= r; ++i)
                sum += i >= 0 && i < length ? data[index(c, i)] : 0;
            for (int i = 0; i < length; ++i) {
                line[static_cast<size_t>(i)] = sum * scale;
                int out = i - r, in = i + r + 1;
                sum += (in < length ? data[index(c, in)] : 0) - (out >= 0 ? data[index(c, out)] : 0);
            }
            for (int i = 0; i < length; ++i)
                data[index(c, i)] = line[static_cast<size_t>(i)];
        }
    };
    for (int round = 0; round < 3; ++round) {
        pass(height, width, [&](int row, int i) { return static_cast<size_t>(row) * width + i; });
        pass(width, height, [&](int col, int i) { return static_cast<size_t>(i) * width + col; });
    }
}

void drawShadow(const DisplayItem& item, gfx::Canvas& canvas, float offsetX, float offsetY)
{
    if (!item.shadowMask) {
        int pad = static_cast<int>(std::ceil(item.blur)) + 2;
        int w = static_cast<int>(std::ceil(item.width)) + 2 * pad;
        int h = static_cast<int>(std::ceil(item.height)) + 2 * pad;
        if (static_cast<int64_t>(w) * h > 16'000'000)
            return;
        gfx::Canvas shape(w, h);
        shape.enableAlpha();
        shape.clear({ 0, 0, 0, 0 });
        auto path = gfx::Path::roundedRect(static_cast<float>(pad), static_cast<float>(pad), item.width, item.height, item.radii);
        gfx::fillPolygons(shape, path.flatten({}), gfx::FillRule::NonZero, { 255, 255, 255, 255 });
        std::vector<float> alpha(static_cast<size_t>(w) * h);
        for (size_t i = 0; i < alpha.size(); ++i)
            alpha[i] = static_cast<float>(shape.pixels()[i] >> 24);
        int radius = static_cast<int>(std::lround(item.blur / 2)); // CSS blur radius = 2 sigma
        if (radius > 0)
            boxBlur(alpha, w, h, radius);
        auto mask = std::make_shared<std::vector<uint8_t>>(alpha.size());
        for (size_t i = 0; i < alpha.size(); ++i)
            (*mask)[i] = static_cast<uint8_t>(std::clamp(alpha[i], 0.f, 255.f));
        item.shadowMask = std::move(mask);
        item.shadowWidth = w;
        item.shadowHeight = h;
        item.shadowPad = pad;
    }
    int x = static_cast<int>(std::floor(item.x + offsetX)) - item.shadowPad;
    int y = static_cast<int>(std::floor(item.y + offsetY)) - item.shadowPad;
    canvas.drawMask(x, y, item.shadowMask->data(), item.shadowWidth, item.shadowHeight, item.shadowWidth, item.color);
}

} // namespace

DisplayList scaleDisplayList(const DisplayList& list, float f)
{
    DisplayList out;
    out.background = list.background;
    out.width = list.width * f;
    out.height = list.height * f;
    for (StickyGroup g : list.sticky) {
        g.top *= f;
        g.normalTop *= f;
        g.height *= f;
        g.limitBottom *= f;
        out.sticky.push_back(g);
    }
    out.items.reserve(list.items.size());
    for (const DisplayItem& source : list.items) {
        DisplayItem item = source;
        item.scaled.reset(); // caches are for the old size
        item.shadowMask.reset();
        for (float* v : { &item.x, &item.y, &item.width, &item.height, &item.x2, &item.y2, &item.baseline, &item.clipX, &item.clipY,
                          &item.clipWidth, &item.clipHeight, &item.innerX, &item.innerY, &item.innerWidth, &item.innerHeight, &item.blur,
                          &item.maskX, &item.maskY, &item.maskWidth, &item.maskHeight, &item.letterSpacing, &item.wordSpacing,
                          &item.tileWidth, &item.tileHeight })
            *v *= f;
        for (float& r : item.radii)
            r *= f;
        for (float& r : item.innerRadii)
            r *= f;
        if (item.font) {
            if (const layout::Font* bigger = item.font->withSize(item.font->size() * f))
                item.font = bigger;
        }
        out.items.push_back(std::move(item));
    }
    return out;
}

void rasterize(const DisplayList& list, gfx::Canvas& canvas, float offsetX, float pageOffsetY, std::optional<float> fixedOffsetY)
{
    struct Clip {
        int x0, y0, x1, y1;
    };
    std::vector<Clip> saved;
    auto currentClip = [&] { return Clip { canvas.clipLeft(), canvas.clipTop(), canvas.clipRight(), canvas.clipBottom() }; };
    Clip outer = currentClip();

    // How far the page is scrolled, for position: sticky.
    float scroll = (fixedOffsetY ? *fixedOffsetY : 0) - pageOffsetY;
    std::vector<float> stickyShift;
    for (const StickyGroup& g : list.sticky)
        stickyShift.push_back(std::clamp(scroll + g.top - g.normalTop, 0.f, std::max(0.f, g.limitBottom - g.height - g.normalTop)));

    for (const DisplayItem& item : list.items) {
        float offsetY = item.fixed && fixedOffsetY ? *fixedOffsetY : pageOffsetY;
        if (item.sticky >= 0 && static_cast<size_t>(item.sticky) < stickyShift.size())
            offsetY += stickyShift[static_cast<size_t>(item.sticky)];
        if (item.kind == DisplayItem::Kind::PushClip) {
            Clip c = currentClip();
            saved.push_back(c);
            int x0 = std::max(c.x0, static_cast<int>(std::floor(item.x + offsetX)));
            int y0 = std::max(c.y0, static_cast<int>(std::floor(item.y + offsetY)));
            int x1 = std::min(c.x1, static_cast<int>(std::ceil(item.x + item.width + offsetX)));
            int y1 = std::min(c.y1, static_cast<int>(std::ceil(item.y + item.height + offsetY)));
            canvas.setClip(x0, y0, std::max(0, x1 - x0), std::max(0, y1 - y0));
            continue;
        }
        if (item.kind == DisplayItem::Kind::PopClip) {
            Clip c = saved.empty() ? outer : saved.back();
            if (!saved.empty())
                saved.pop_back();
            canvas.setClip(c.x0, c.y0, c.x1 - c.x0, c.y1 - c.y0);
            continue;
        }

        auto top = static_cast<float>(canvas.clipTop());
        auto bottom = static_cast<float>(canvas.clipBottom());
        if (top >= bottom || canvas.clipLeft() >= canvas.clipRight())
            continue; // fully clipped
        // Skip anything entirely above or below the visible area.
        float y0 = item.y + offsetY, y1 = y0 + item.height;
        if (item.kind == DisplayItem::Kind::Text && item.font) {
            y0 = item.baseline + offsetY - item.font->size() * 1.5f;
            y1 = item.baseline + offsetY + item.font->size();
        } else if (item.kind == DisplayItem::Kind::Image) {
            y0 = item.clipY + offsetY;
            y1 = y0 + item.clipHeight;
        } else if (item.kind == DisplayItem::Kind::Shadow) {
            y0 -= item.blur + 2;
            y1 += item.blur + 2;
        } else if (item.kind == DisplayItem::Kind::Line) {
            y0 = std::min(item.y, item.y2) + offsetY - item.width;
            y1 = std::max(item.y, item.y2) + offsetY + item.width;
        } else if (item.kind == DisplayItem::Kind::Disc || item.kind == DisplayItem::Kind::Circle) {
            y0 = item.y + offsetY - item.width - 1;
            y1 = item.y + offsetY + item.width + 1;
        }
        if (y1 < top || y0 > bottom)
            continue;

        switch (item.kind) {
        case DisplayItem::Kind::Rect:
            canvas.fillRect(item.x + offsetX, item.y + offsetY, item.width, item.height, item.color);
            break;
        case DisplayItem::Kind::Text:
            if (item.font)
                item.font->draw(canvas, item.text, item.x + offsetX, item.baseline + offsetY, item.color, item.letterSpacing, item.wordSpacing);
            break;
        case DisplayItem::Kind::Disc:
            canvas.fillCircle(item.x + offsetX, item.y + offsetY, item.width, item.color);
            break;
        case DisplayItem::Kind::Circle:
            canvas.strokeCircle(item.x + offsetX, item.y + offsetY, item.width, item.height, item.color);
            break;
        case DisplayItem::Kind::Image:
            drawImageItem(item, canvas, offsetX, offsetY);
            break;
        case DisplayItem::Kind::Line:
            canvas.drawLine(item.x + offsetX, item.y + offsetY, item.x2 + offsetX, item.y2 + offsetY, item.width, item.color);
            break;
        case DisplayItem::Kind::RoundRect: {
            auto path = gfx::Path::roundedRect(item.x + offsetX, item.y + offsetY, item.width, item.height, item.radii);
            gfx::fillPolygons(canvas, path.flatten({}), gfx::FillRule::NonZero, item.color);
            break;
        }
        case DisplayItem::Kind::RoundBorder: {
            auto ring = gfx::Path::roundedRect(item.x + offsetX, item.y + offsetY, item.width, item.height, item.radii).flatten({});
            auto inner = gfx::Path::roundedRect(item.innerX + offsetX, item.innerY + offsetY, item.innerWidth, item.innerHeight, item.innerRadii).flatten({});
            ring.insert(ring.end(), inner.begin(), inner.end());
            gfx::fillPolygons(canvas, ring, gfx::FillRule::EvenOdd, item.color);
            break;
        }
        case DisplayItem::Kind::Shadow:
            drawShadow(item, canvas, offsetX, offsetY);
            break;
        case DisplayItem::Kind::PushClip:
        case DisplayItem::Kind::PopClip:
            break;
        }
    }
}

} // namespace talon::paint
