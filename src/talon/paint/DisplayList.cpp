#include "talon/paint/DisplayList.h"

#include <algorithm>
#include <charconv>
#include <cmath>

#include "talon/paint/Color.h"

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

std::string toAlpha(int n, bool upper)
{
    std::string out;
    while (n > 0) {
        --n;
        out.insert(out.begin(), static_cast<char>((upper ? 'A' : 'a') + n % 26));
        n /= 26;
    }
    return out;
}

std::string toRoman(int n, bool upper)
{
    static const std::pair<int, const char*> numerals[] = {
        { 1000, "m" }, { 900, "cm" }, { 500, "d" }, { 400, "cd" }, { 100, "c" }, { 90, "xc" },
        { 50, "l" }, { 40, "xl" }, { 10, "x" }, { 9, "ix" }, { 5, "v" }, { 4, "iv" }, { 1, "i" },
    };
    std::string out;
    for (auto [value, text] : numerals) {
        for (; n >= value; n -= value)
            out += text;
    }
    if (upper) {
        for (char& c : out)
            c = static_cast<char>(c - 32);
    }
    return out;
}

// The position of an <li> in its list, counting from <ol start>.
int listItemNumber(const dom::Element& item)
{
    int number = 1;
    const dom::Node* parent = item.parent();
    if (!parent)
        return number;
    if (parent->isElement()) {
        const std::string* start = static_cast<const dom::Element*>(parent)->getAttribute("start");
        if (start)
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
    Builder(DisplayList& list, layout::FontProvider& fonts) : m_list(list), m_fonts(fonts) {}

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
    }

private:
    using Rect = layout::Rect;

    static uint8_t blendOverWhite(uint8_t c, uint8_t a) { return static_cast<uint8_t>((c * a + 255 * (255 - a)) / 255); }

    gfx::Color faded(gfx::Color c) const
    {
        c.a = static_cast<uint8_t>(std::lround(static_cast<float>(c.a) * m_opacity));
        return c;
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
        m_list.items.push_back(std::move(item));
    }

    void paintBox(const LayoutBox& box)
    {
        if (box.kind == LayoutBox::Kind::InlineRun) {
            paintLines(box);
            return;
        }

        const css::ComputedStyle& s = *box.style;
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
            return;
        }

        if (visible) {
            Rect border = box.borderBox();
            // CSS mask icons are a colored box cut into a shape; without mask
            // support, a solid square is worse than nothing.
            auto masked = [&](std::string_view name) {
                const std::string& v = prop(s, name);
                return !v.empty() && v != "none";
            };
            bool hasMask = masked("mask-image") || masked("-webkit-mask-image") || masked("mask") || masked("-webkit-mask");
            if (&box != m_skipBackground && !hasMask) {
                if (auto background = parseColor(prop(s, "background-color"), color))
                    addRect(border.x, border.y, border.width, border.height, *background);
            }
            auto sideColor = [&](std::string_view side) {
                return parseColor(prop(s, "border-" + std::string(side) + "-color"), color).value_or(color);
            };
            addRect(border.x, border.y, border.width, box.border.top, sideColor("top"));
            addRect(border.x, border.bottom() - box.border.bottom, border.width, box.border.bottom, sideColor("bottom"));
            addRect(border.x, border.y, box.border.left, border.height, sideColor("left"));
            addRect(border.right() - box.border.right, border.y, box.border.right, border.height, sideColor("right"));

            // Images don't load yet: outline where they will go.
            if (box.replaced && box.element() && box.element()->tagName() == "img" && box.content.width > 0 && box.content.height > 0) {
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

        for (const auto& child : box.children)
            paintBox(*child);
        m_opacity = savedOpacity;
    }

    void paintMarker(const LayoutBox& box, gfx::Color color)
    {
        std::string type = prop(*box.style, "list-style-type");
        if (type.empty())
            type = "disc";
        if (type == "none")
            return;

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
            m_list.items.push_back(std::move(item));
            return;
        }

        int n = box.element() ? listItemNumber(*box.element()) : 1;
        std::string label;
        if (type == "lower-alpha" || type == "lower-latin")
            label = toAlpha(n, false);
        else if (type == "upper-alpha" || type == "upper-latin")
            label = toAlpha(n, true);
        else if (type == "lower-roman")
            label = toRoman(n, false);
        else if (type == "upper-roman")
            label = toRoman(n, true);
        else
            label = std::to_string(n);
        label += ".";

        DisplayItem item;
        item.kind = DisplayItem::Kind::Text;
        item.text = label;
        item.font = &font;
        item.x = box.content.x - font.measure(label) - fs * 0.4f;
        item.baseline = baseline;
        item.y = baseline - font.ascent();
        item.color = faded(color);
        m_list.items.push_back(std::move(item));
    }

    void paintLines(const LayoutBox& run)
    {
        for (const auto& line : run.lines) {
            for (const auto& f : line.fragments) {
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
                if (item.color.a == 0)
                    continue;
                m_list.items.push_back(std::move(item));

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
    const LayoutBox* m_skipBackground = nullptr;
    float m_opacity = 1;
};

} // namespace

DisplayList buildDisplayList(const layout::LayoutBox& root, layout::FontProvider& fonts)
{
    DisplayList list;
    Builder(list, fonts).paintRoot(root);
    return list;
}

void rasterize(const DisplayList& list, gfx::Canvas& canvas, float offsetX, float offsetY)
{
    auto top = static_cast<float>(canvas.clipTop());
    auto bottom = static_cast<float>(canvas.clipBottom());
    for (const DisplayItem& item : list.items) {
        // Skip anything entirely above or below the visible area.
        float y0 = item.y + offsetY, y1 = y0 + item.height;
        if (item.kind == DisplayItem::Kind::Text && item.font) {
            y0 = item.baseline + offsetY - item.font->size() * 1.5f;
            y1 = item.baseline + offsetY + item.font->size();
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
                item.font->draw(canvas, item.text, item.x + offsetX, item.baseline + offsetY, item.color);
            break;
        case DisplayItem::Kind::Disc:
            canvas.fillCircle(item.x + offsetX, item.y + offsetY, item.width, item.color);
            break;
        case DisplayItem::Kind::Circle:
            canvas.strokeCircle(item.x + offsetX, item.y + offsetY, item.width, item.height, item.color);
            break;
        }
    }
}

} // namespace talon::paint
