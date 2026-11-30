#include "talon/paint/Gradient.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <numbers>
#include <optional>
#include <string>
#include <vector>

#include "talon/paint/Color.h"

namespace talon::paint {

namespace {

constexpr float kPi = std::numbers::pi_v<float>;

std::string lowercase(std::string_view s)
{
    std::string out(s);
    for (char& c : out)
        c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    return out;
}

std::string_view trim(std::string_view s)
{
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\n'))
        s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\n'))
        s.remove_suffix(1);
    return s;
}

// Splits on top-level `separator` (not inside parentheses).
std::vector<std::string> split(std::string_view s, char separator)
{
    std::vector<std::string> parts;
    std::string current;
    int depth = 0;
    for (char c : s) {
        if (c == '(')
            ++depth;
        else if (c == ')')
            --depth;
        if (c == separator && depth == 0) {
            parts.push_back(std::string(trim(current)));
            current.clear();
        } else {
            current += c;
        }
    }
    parts.push_back(std::string(trim(current)));
    return parts;
}

// A stop position: a fraction of the gradient line, or px along it.
struct Position {
    float value = 0;
    bool px = false;
};

std::optional<Position> parsePosition(std::string_view token)
{
    float n = 0;
    auto [end, error] = std::from_chars(token.data(), token.data() + token.size(), n);
    if (error != std::errc())
        return std::nullopt;
    std::string_view unit(end, static_cast<size_t>(token.data() + token.size() - end));
    if (unit == "%")
        return Position { n / 100, false };
    if (unit == "px" || (unit.empty() && n == 0))
        return Position { n, true };
    if (unit == "em" || unit == "rem")
        return Position { n * 16, true };
    return std::nullopt;
}

std::optional<float> parseAngle(std::string_view token)
{
    float n = 0;
    auto [end, error] = std::from_chars(token.data(), token.data() + token.size(), n);
    if (error != std::errc())
        return std::nullopt;
    std::string_view unit(end, static_cast<size_t>(token.data() + token.size() - end));
    if (unit == "deg" || (unit.empty() && n == 0))
        return n;
    if (unit == "turn")
        return n * 360;
    if (unit == "rad")
        return n * 180 / kPi;
    if (unit == "grad")
        return n * 0.9f;
    return std::nullopt;
}

struct Stop {
    gfx::Color color;
    std::optional<Position> position;
};

struct Gradient {
    bool radial = false;
    bool repeating = false;
    // Linear: angle in degrees (0 = to top, clockwise), or a corner keyword.
    float angle = 180;
    std::string corner; // "top right" etc. for "to top right"
    // Radial
    bool circle = false;
    std::string size = "farthest-corner";
    std::optional<Position> radiusX, radiusY; // explicit sizes
    Position centerX { 0.5f, false }, centerY { 0.5f, false };
    std::vector<Stop> stops;
};

// "left", "center", "30%", "10px" -> a position along an axis
std::optional<Position> axisPosition(std::string_view token)
{
    if (token == "left" || token == "top")
        return Position { 0, false };
    if (token == "center")
        return Position { 0.5f, false };
    if (token == "right" || token == "bottom")
        return Position { 1, false };
    return parsePosition(token);
}

std::vector<std::string> words(std::string_view s)
{
    std::vector<std::string> out;
    for (const std::string& w : split(s, ' ')) {
        if (!w.empty())
            out.push_back(w);
    }
    return out;
}

bool parseStops(const std::vector<std::string>& args, size_t first, Gradient& g)
{
    for (size_t i = first; i < args.size(); ++i) {
        auto parts = words(args[i]);
        if (parts.empty())
            return false;
        auto color = parseColor(parts[0]);
        if (!color) {
            if (parts.size() == 1 && parsePosition(parts[0]))
                continue; // a color hint ("50%" between stops): ignored
            return false;
        }
        Stop stop { *color, parts.size() > 1 ? parsePosition(parts[1]) : std::nullopt };
        g.stops.push_back(stop);
        if (parts.size() > 2) // "red 10% 20%": two stops of the same color
            g.stops.push_back({ *color, parsePosition(parts[2]) });
    }
    return g.stops.size() >= 1;
}

std::optional<Gradient> parseGradient(std::string_view value)
{
    std::string v = lowercase(trim(value));
    size_t open = v.find('(');
    if (open == std::string::npos || v.back() != ')')
        return std::nullopt;
    std::string name(trim(std::string_view(v).substr(0, open)));
    bool webkit = name.starts_with("-webkit-");
    if (webkit)
        name = name.substr(8);
    Gradient g;
    g.repeating = name.starts_with("repeating-");
    if (g.repeating)
        name = name.substr(10);
    if (name != "linear-gradient" && name != "radial-gradient")
        return std::nullopt;
    g.radial = name == "radial-gradient";

    auto args = split(std::string_view(v).substr(open + 1, v.size() - open - 2), ',');
    if (args.empty())
        return std::nullopt;

    size_t firstStop = 0;
    const std::string& head = args[0];
    if (!g.radial) {
        if (auto angle = parseAngle(head)) {
            g.angle = webkit ? 90 - *angle : *angle; // old syntax: 0deg = to right, counter-clockwise
            firstStop = 1;
        } else if (head.starts_with("to ")) {
            std::string sides(trim(std::string_view(head).substr(3)));
            if (sides == "top") g.angle = 0;
            else if (sides == "right") g.angle = 90;
            else if (sides == "bottom") g.angle = 180;
            else if (sides == "left") g.angle = 270;
            else g.corner = sides;
            firstStop = 1;
        } else if (webkit && !parseColor(head)) {
            // -webkit-linear-gradient(top, ...) names the starting side.
            if (head == "top") g.angle = 180;
            else if (head == "bottom") g.angle = 0;
            else if (head == "left") g.angle = 90;
            else if (head == "right") g.angle = 270;
            firstStop = 1;
        }
    } else if (!parseColor(words(head).empty() ? "" : words(head)[0])) {
        // [circle | ellipse] [size] [at x y]
        auto parts = words(head);
        size_t i = 0;
        for (; i < parts.size() && parts[i] != "at"; ++i) {
            const std::string& p = parts[i];
            if (p == "circle")
                g.circle = true;
            else if (p == "ellipse")
                g.circle = false;
            else if (p == "closest-side" || p == "closest-corner" || p == "farthest-side" || p == "farthest-corner")
                g.size = p;
            else if (auto length = parsePosition(p)) {
                if (!g.radiusX)
                    g.radiusX = length;
                else
                    g.radiusY = length;
            }
        }
        if (g.radiusX && !g.radiusY)
            g.circle = true;
        if (i < parts.size()) { // at x [y]
            if (i + 1 < parts.size()) {
                std::string x = parts[i + 1], y = i + 2 < parts.size() ? parts[i + 2] : "center";
                if (x == "top" || x == "bottom")
                    std::swap(x, y);
                g.centerX = axisPosition(x).value_or(Position { 0.5f, false });
                g.centerY = axisPosition(y).value_or(Position { 0.5f, false });
            }
        }
        firstStop = 1;
    }
    if (!parseStops(args, firstStop, g))
        return std::nullopt;
    if (g.stops.size() == 1)
        g.stops.push_back(g.stops.front());
    return g;
}

struct ResolvedStop {
    float position;
    float r, g, b, a; // premultiplied, 0..1
};

// Fills in missing stop positions (CSS Images 3: "color stop fixup").
std::vector<ResolvedStop> resolveStops(const std::vector<Stop>& stops, float length)
{
    size_t n = stops.size();
    std::vector<std::optional<float>> pos(n);
    for (size_t i = 0; i < n; ++i) {
        if (stops[i].position)
            pos[i] = stops[i].position->px ? (length > 0 ? stops[i].position->value / length : 0) : stops[i].position->value;
    }
    if (!pos[0])
        pos[0] = 0;
    if (!pos[n - 1])
        pos[n - 1] = 1;
    float largest = *pos[0];
    for (size_t i = 0; i < n; ++i) { // never go backwards
        if (pos[i]) {
            pos[i] = std::max(*pos[i], largest);
            largest = *pos[i];
        }
    }
    for (size_t i = 1; i < n; ++i) { // spread unpositioned stops evenly
        if (pos[i])
            continue;
        size_t j = i;
        while (!pos[j])
            ++j;
        float start = *pos[i - 1], end = *pos[j];
        for (size_t k = i; k < j; ++k)
            pos[k] = start + (end - start) * static_cast<float>(k - i + 1) / static_cast<float>(j - i + 1);
    }
    std::vector<ResolvedStop> out;
    for (size_t i = 0; i < n; ++i) {
        const gfx::Color& c = stops[i].color;
        float a = static_cast<float>(c.a) / 255;
        out.push_back({ *pos[i], static_cast<float>(c.r) / 255 * a, static_cast<float>(c.g) / 255 * a, static_cast<float>(c.b) / 255 * a, a });
    }
    return out;
}

uint32_t colorAt(const std::vector<ResolvedStop>& stops, float t, bool repeating)
{
    if (repeating) {
        float first = stops.front().position, last = stops.back().position, span = last - first;
        if (span > 1e-6f)
            t = first + std::fmod(std::fmod(t - first, span) + span, span);
    }
    const ResolvedStop* lo = &stops.front();
    const ResolvedStop* hi = &stops.back();
    if (t <= lo->position) {
        hi = lo;
    } else if (t >= hi->position) {
        lo = hi;
    } else {
        for (size_t i = 1; i < stops.size(); ++i) {
            if (t <= stops[i].position) {
                lo = &stops[i - 1];
                hi = &stops[i];
                break;
            }
        }
    }
    float f = hi->position > lo->position ? (t - lo->position) / (hi->position - lo->position) : 0;
    float a = lo->a + (hi->a - lo->a) * f;
    if (a <= 0)
        return 0;
    auto channel = [&](float x, float y) { return static_cast<uint32_t>(std::clamp((x + (y - x) * f) / a, 0.f, 1.f) * 255 + 0.5f); };
    return (static_cast<uint32_t>(a * 255 + 0.5f) << 24) | (channel(lo->r, hi->r) << 16) | (channel(lo->g, hi->g) << 8) | channel(lo->b, hi->b);
}

class GradientSource final : public gfx::VectorSource {
public:
    explicit GradientSource(Gradient g) : m_gradient(std::move(g)) {}

    gfx::Image render(int width, int height) const override
    {
        width = std::clamp(width, 1, 8192);
        height = std::clamp(height, 1, 8192);
        gfx::Image image(width, height, std::vector<uint32_t>(static_cast<size_t>(width) * height));
        auto w = static_cast<float>(width), h = static_cast<float>(height);
        const Gradient& g = m_gradient;

        if (!g.radial) {
            float angle = g.angle;
            if (!g.corner.empty()) {
                // "to top right": the line points so that its perpendicular
                // passes through the other two corners.
                bool top = g.corner.find("top") != std::string::npos, left = g.corner.find("left") != std::string::npos;
                angle = std::atan2(left ? -h : h, top ? w : -w) * 180 / kPi;
            }
            float rad = angle * kPi / 180;
            float dx = std::sin(rad), dy = -std::cos(rad);
            float length = std::abs(w * dx) + std::abs(h * dy);
            auto stops = resolveStops(g.stops, length);
            for (int y = 0; y < height; ++y) {
                for (int x = 0; x < width; ++x) {
                    float px = static_cast<float>(x) + 0.5f - w / 2, py = static_cast<float>(y) + 0.5f - h / 2;
                    float t = (px * dx + py * dy) / length + 0.5f;
                    image.pixels[static_cast<size_t>(y) * width + x] = colorAt(stops, t, g.repeating);
                }
            }
            return image;
        }

        auto resolve = [](const Position& p, float size) { return p.px ? p.value : p.value * size; };
        float cx = resolve(g.centerX, w), cy = resolve(g.centerY, h);
        float left = cx, right = w - cx, top = cy, bottom = h - cy;
        float rx, ry;
        if (g.radiusX) {
            rx = resolve(*g.radiusX, w);
            ry = g.circle ? rx : resolve(g.radiusY.value_or(*g.radiusX), h);
        } else {
            float nearX = std::min(left, right), farX = std::max(left, right);
            float nearY = std::min(top, bottom), farY = std::max(top, bottom);
            if (g.size == "closest-side") {
                rx = g.circle ? std::min(nearX, nearY) : nearX;
                ry = g.circle ? rx : nearY;
            } else if (g.size == "farthest-side") {
                rx = g.circle ? std::max(farX, farY) : farX;
                ry = g.circle ? rx : farY;
            } else if (g.size == "closest-corner") {
                rx = ry = std::hypot(nearX, nearY);
                if (!g.circle) {
                    rx = nearX * std::sqrt(2.f);
                    ry = nearY * std::sqrt(2.f);
                }
            } else { // farthest-corner
                rx = ry = std::hypot(farX, farY);
                if (!g.circle) {
                    rx = farX * std::sqrt(2.f);
                    ry = farY * std::sqrt(2.f);
                }
            }
        }
        rx = std::max(rx, 1e-3f);
        ry = std::max(ry, 1e-3f);
        auto stops = resolveStops(g.stops, rx);
        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; ++x) {
                float px = (static_cast<float>(x) + 0.5f - cx) / rx, py = (static_cast<float>(y) + 0.5f - cy) / ry;
                image.pixels[static_cast<size_t>(y) * width + x] = colorAt(stops, std::sqrt(px * px + py * py), g.repeating);
            }
        }
        return image;
    }

private:
    Gradient m_gradient;
};

} // namespace

std::shared_ptr<const gfx::Image> gradientImage(std::string_view cssValue)
{
    // With several background layers, the first one is used. (split() only
    // breaks at top-level commas, so a gradient's own commas are safe.)
    auto layers = split(trim(cssValue), ',');
    auto gradient = parseGradient(layers.front());
    if (!gradient)
        return nullptr;
    auto image = std::make_shared<gfx::Image>();
    image->vector = std::make_shared<GradientSource>(std::move(*gradient));
    return image; // width/height 0: no natural size
}

} // namespace talon::paint
