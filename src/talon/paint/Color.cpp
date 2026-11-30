#include "talon/paint/Color.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <string>
#include <vector>

namespace talon::paint {

namespace {

struct NamedColor {
    std::string_view name;
    uint32_t rgb;
};

// The CSS named colors that show up on real pages.
constexpr NamedColor kNamedColors[] = {
    { "black", 0x000000 }, { "white", 0xffffff }, { "red", 0xff0000 }, { "green", 0x008000 },
    { "blue", 0x0000ff }, { "yellow", 0xffff00 }, { "orange", 0xffa500 }, { "purple", 0x800080 },
    { "gray", 0x808080 }, { "grey", 0x808080 }, { "silver", 0xc0c0c0 }, { "maroon", 0x800000 },
    { "olive", 0x808000 }, { "lime", 0x00ff00 }, { "aqua", 0x00ffff }, { "cyan", 0x00ffff },
    { "teal", 0x008080 }, { "navy", 0x000080 }, { "fuchsia", 0xff00ff }, { "magenta", 0xff00ff },
    { "pink", 0xffc0cb }, { "brown", 0xa52a2a }, { "gold", 0xffd700 }, { "indigo", 0x4b0082 },
    { "violet", 0xee82ee }, { "tomato", 0xff6347 }, { "coral", 0xff7f50 }, { "salmon", 0xfa8072 },
    { "crimson", 0xdc143c }, { "darkred", 0x8b0000 }, { "darkgreen", 0x006400 }, { "darkblue", 0x00008b },
    { "darkgray", 0xa9a9a9 }, { "darkgrey", 0xa9a9a9 }, { "dimgray", 0x696969 }, { "dimgrey", 0x696969 },
    { "lightgray", 0xd3d3d3 }, { "lightgrey", 0xd3d3d3 }, { "gainsboro", 0xdcdcdc }, { "whitesmoke", 0xf5f5f5 },
    { "lightblue", 0xadd8e6 }, { "skyblue", 0x87ceeb }, { "steelblue", 0x4682b4 }, { "royalblue", 0x4169e1 },
    { "dodgerblue", 0x1e90ff }, { "cornflowerblue", 0x6495ed }, { "lightgreen", 0x90ee90 }, { "seagreen", 0x2e8b57 },
    { "forestgreen", 0x228b22 }, { "limegreen", 0x32cd32 }, { "orangered", 0xff4500 }, { "darkorange", 0xff8c00 },
    { "khaki", 0xf0e68c }, { "beige", 0xf5f5dc }, { "ivory", 0xfffff0 }, { "linen", 0xfaf0e6 },
    { "lavender", 0xe6e6fa }, { "plum", 0xdda0dd }, { "orchid", 0xda70d6 }, { "tan", 0xd2b48c },
    { "chocolate", 0xd2691e }, { "sienna", 0xa0522d }, { "slategray", 0x708090 }, { "slategrey", 0x708090 },
    { "lightyellow", 0xffffe0 }, { "aliceblue", 0xf0f8ff }, { "ghostwhite", 0xf8f8ff }, { "honeydew", 0xf0fff0 },
    { "mintcream", 0xf5fffa }, { "azure", 0xf0ffff }, { "snow", 0xfffafa }, { "seashell", 0xfff5ee },
    { "wheat", 0xf5deb3 }, { "turquoise", 0x40e0d0 }, { "goldenrod", 0xdaa520 }, { "firebrick", 0xb22222 },
};

std::string lowercase(std::string_view s)
{
    std::string out(s);
    for (char& c : out)
        c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    return out;
}

int hexDigit(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    return -1;
}

uint8_t toByte(float v) { return static_cast<uint8_t>(std::lround(std::clamp(v, 0.f, 255.f))); }

// Splits "a, b, c" or "a b c / d" into components.
std::vector<std::string> components(std::string_view s)
{
    std::vector<std::string> parts;
    std::string current;
    for (char c : s) {
        if (c == ',' || c == ' ' || c == '/') {
            if (!current.empty())
                parts.push_back(std::move(current));
            current.clear();
        } else {
            current += c;
        }
    }
    if (!current.empty())
        parts.push_back(std::move(current));
    return parts;
}

std::optional<float> number(std::string_view s, float percentScale)
{
    float v = 0;
    auto [end, error] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (error != std::errc())
        return std::nullopt;
    std::string_view unit(end, static_cast<size_t>(s.data() + s.size() - end));
    if (unit == "%")
        return v * percentScale / 100;
    if (unit.empty() || unit == "deg")
        return v;
    return std::nullopt;
}

gfx::Color fromHsl(float h, float s, float l, float a)
{
    h = std::fmod(std::fmod(h, 360.f) + 360.f, 360.f) / 360.f;
    auto hue = [](float p, float q, float t) {
        if (t < 0) t += 1;
        if (t > 1) t -= 1;
        if (t < 1.f / 6) return p + (q - p) * 6 * t;
        if (t < 1.f / 2) return q;
        if (t < 2.f / 3) return p + (q - p) * (2.f / 3 - t) * 6;
        return p;
    };
    float q = l < 0.5f ? l * (1 + s) : l + s - l * s;
    float p = 2 * l - q;
    return { toByte(hue(p, q, h + 1.f / 3) * 255), toByte(hue(p, q, h) * 255), toByte(hue(p, q, h - 1.f / 3) * 255), toByte(a * 255) };
}

} // namespace

std::optional<gfx::Color> parseColor(std::string_view value, gfx::Color currentColor)
{
    std::string v = lowercase(value);
    while (!v.empty() && v.back() == ' ')
        v.pop_back();
    while (!v.empty() && v.front() == ' ')
        v.erase(0, 1);
    if (v.empty())
        return std::nullopt;

    if (v == "transparent")
        return gfx::Color { 0, 0, 0, 0 };
    if (v == "currentcolor")
        return currentColor;

    if (v[0] == '#') {
        std::string_view hex = std::string_view(v).substr(1);
        if (!std::all_of(hex.begin(), hex.end(), [](char c) { return hexDigit(c) >= 0; }))
            return std::nullopt;
        auto pair = [&](size_t i) { return static_cast<uint8_t>(hexDigit(hex[i]) * 16 + hexDigit(hex[i + 1])); };
        auto single = [&](size_t i) { return static_cast<uint8_t>(hexDigit(hex[i]) * 17); };
        if (hex.size() == 3 || hex.size() == 4)
            return gfx::Color { single(0), single(1), single(2), hex.size() == 4 ? single(3) : uint8_t(255) };
        if (hex.size() == 6 || hex.size() == 8)
            return gfx::Color { pair(0), pair(2), pair(4), hex.size() == 8 ? pair(6) : uint8_t(255) };
        return std::nullopt;
    }

    size_t open = v.find('(');
    if (open != std::string::npos && v.back() == ')') {
        std::string function = v.substr(0, open);
        std::string inside = v.substr(open + 1, v.size() - open - 2);

        if (function == "light-dark") {
            // light-dark(<light>, <dark>): take the first argument.
            int depth = 0;
            for (size_t i = 0; i < inside.size(); ++i) {
                if (inside[i] == '(')
                    ++depth;
                else if (inside[i] == ')')
                    --depth;
                else if (inside[i] == ',' && depth == 0)
                    return parseColor(std::string_view(inside).substr(0, i), currentColor);
            }
            return std::nullopt;
        }

        auto parts = components(inside);
        if (parts.size() < 3 || parts.size() > 4)
            return std::nullopt;
        float alpha = 1;
        if (parts.size() == 4) {
            auto a = number(parts[3], 1);
            if (!a)
                return std::nullopt;
            alpha = std::clamp(*a, 0.f, 1.f);
        }

        if (function == "rgb" || function == "rgba") {
            auto r = number(parts[0], 255), g = number(parts[1], 255), b = number(parts[2], 255);
            if (!r || !g || !b)
                return std::nullopt;
            return gfx::Color { toByte(*r), toByte(*g), toByte(*b), toByte(alpha * 255) };
        }
        if (function == "hsl" || function == "hsla") {
            auto h = number(parts[0], 360), s = number(parts[1], 1), l = number(parts[2], 1);
            if (!h || !s || !l)
                return std::nullopt;
            return fromHsl(*h, std::clamp(*s, 0.f, 1.f), std::clamp(*l, 0.f, 1.f), alpha);
        }
        return std::nullopt;
    }

    for (const auto& named : kNamedColors) {
        if (named.name == v)
            return gfx::Color { uint8_t(named.rgb >> 16), uint8_t(named.rgb >> 8), uint8_t(named.rgb), 255 };
    }
    return std::nullopt;
}

} // namespace talon::paint
