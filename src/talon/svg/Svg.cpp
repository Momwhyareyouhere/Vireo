#include "talon/svg/Svg.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <unordered_map>

#include "talon/gfx/Path.h"
#include "talon/html/Parser.h"
#include "talon/paint/Color.h"

namespace talon::svg {

using dom::Element;
using gfx::Point;
using gfx::Transform;

namespace {

std::string lowercase(std::string_view s)
{
    std::string out(s);
    for (char& c : out)
        c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    return out;
}

bool isSeparator(char c) { return c == ' ' || c == ',' || c == '\t' || c == '\n' || c == '\r'; }

// Reads numbers from SVG attribute syntax: "1,2 -3.5.5e2".
class NumberReader {
public:
    explicit NumberReader(std::string_view text) : m_text(text) {}

    void skip()
    {
        while (m_pos < m_text.size() && isSeparator(m_text[m_pos]))
            ++m_pos;
    }
    bool atEnd()
    {
        skip();
        return m_pos >= m_text.size();
    }
    char peek()
    {
        skip();
        return m_pos < m_text.size() ? m_text[m_pos] : '\0';
    }
    void advance() { ++m_pos; }

    bool number(float& out)
    {
        skip();
        if (m_pos < m_text.size() && m_text[m_pos] == '+')
            ++m_pos;
        auto [end, error] = std::from_chars(m_text.data() + m_pos, m_text.data() + m_text.size(), out);
        if (error != std::errc())
            return false;
        m_pos = static_cast<size_t>(end - m_text.data());
        return true;
    }

    // Arc flags can be packed without separators: "a1 1 0 01 1 1"
    bool flag(bool& out)
    {
        skip();
        if (m_pos >= m_text.size() || (m_text[m_pos] != '0' && m_text[m_pos] != '1'))
            return false;
        out = m_text[m_pos++] == '1';
        return true;
    }

private:
    std::string_view m_text;
    size_t m_pos = 0;
};

// Parses SVG path data ("M10 10 h5 a2 2 0 0 1 2 2 z") into a path.
gfx::Path parsePathData(std::string_view d)
{
    gfx::Path path;
    NumberReader r(d);
    char command = 0, previous = 0;
    Point current, start, lastCubic, lastQuad;
    while (!r.atEnd()) {
        char next = r.peek();
        if ((next >= 'a' && next <= 'z') || (next >= 'A' && next <= 'Z')) {
            command = next;
            r.advance();
        } else if (command == 0) {
            break;
        }
        bool relative = command >= 'a' && command <= 'z';
        char upper = static_cast<char>(relative ? command - 32 : command);
        auto point = [&](float x, float y) { return relative ? Point { current.x + x, current.y + y } : Point { x, y }; };
        float x1, y1, x2, y2, x, y;
        bool ok = true;
        switch (upper) {
        case 'M':
            ok = r.number(x) && r.number(y);
            if (ok) {
                current = start = point(x, y);
                path.moveTo(current);
                command = relative ? 'l' : 'L'; // further pairs are lines
            }
            break;
        case 'L':
            ok = r.number(x) && r.number(y);
            if (ok)
                path.lineTo(current = point(x, y));
            break;
        case 'H':
            ok = r.number(x);
            if (ok)
                path.lineTo(current = { relative ? current.x + x : x, current.y });
            break;
        case 'V':
            ok = r.number(y);
            if (ok)
                path.lineTo(current = { current.x, relative ? current.y + y : y });
            break;
        case 'C':
            ok = r.number(x1) && r.number(y1) && r.number(x2) && r.number(y2) && r.number(x) && r.number(y);
            if (ok) {
                Point c1 = point(x1, y1), c2 = point(x2, y2), end = point(x, y);
                path.cubicTo(c1, c2, end);
                lastCubic = c2;
                current = end;
            }
            break;
        case 'S':
            ok = r.number(x2) && r.number(y2) && r.number(x) && r.number(y);
            if (ok) {
                bool smooth = previous == 'C' || previous == 'S';
                Point c1 = smooth ? Point { 2 * current.x - lastCubic.x, 2 * current.y - lastCubic.y } : current;
                Point c2 = point(x2, y2), end = point(x, y);
                path.cubicTo(c1, c2, end);
                lastCubic = c2;
                current = end;
            }
            break;
        case 'Q':
            ok = r.number(x1) && r.number(y1) && r.number(x) && r.number(y);
            if (ok) {
                Point c = point(x1, y1), end = point(x, y);
                path.quadTo(c, end);
                lastQuad = c;
                current = end;
            }
            break;
        case 'T':
            ok = r.number(x) && r.number(y);
            if (ok) {
                bool smooth = previous == 'Q' || previous == 'T';
                Point c = smooth ? Point { 2 * current.x - lastQuad.x, 2 * current.y - lastQuad.y } : current;
                Point end = point(x, y);
                path.quadTo(c, end);
                lastQuad = c;
                current = end;
            }
            break;
        case 'A': {
            float rx, ry, rotation;
            bool large, sweep;
            ok = r.number(rx) && r.number(ry) && r.number(rotation) && r.flag(large) && r.flag(sweep) && r.number(x) && r.number(y);
            if (ok) {
                Point end = point(x, y);
                path.arcTo(rx, ry, rotation, large, sweep, end);
                current = end;
            }
            break;
        }
        case 'Z':
            path.close();
            current = start;
            break;
        default:
            ok = false;
        }
        if (!ok)
            break; // keep what was valid, like browsers
        previous = upper;
    }
    return path;
}

// transform="translate(10) rotate(45 5 5) scale(2)"
Transform parseTransform(std::string_view text)
{
    Transform result;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t open = text.find('(', pos);
        size_t close = text.find(')', open);
        if (open == std::string_view::npos || close == std::string_view::npos)
            break;
        std::string name = lowercase(text.substr(pos, open - pos));
        name.erase(std::remove_if(name.begin(), name.end(), [](char c) { return isSeparator(c); }), name.end());
        std::vector<float> v;
        NumberReader r(text.substr(open + 1, close - open - 1));
        for (float n; r.number(n);)
            v.push_back(n);
        Transform t;
        if (name == "matrix" && v.size() == 6)
            t = { v[0], v[1], v[2], v[3], v[4], v[5] };
        else if (name == "translate" && !v.empty())
            t = Transform::translate(v[0], v.size() > 1 ? v[1] : 0);
        else if (name == "scale" && !v.empty())
            t = Transform::scaling(v[0], v.size() > 1 ? v[1] : v[0]);
        else if (name == "rotate" && !v.empty()) {
            t = Transform::rotate(v[0]);
            if (v.size() == 3)
                t = Transform::translate(-v[1], -v[2]).then(t).then(Transform::translate(v[1], v[2]));
        } else if (name == "skewx" && !v.empty())
            t = Transform::skewX(v[0]);
        else if (name == "skewy" && !v.empty())
            t = Transform::skewY(v[0]);
        result = t.then(result); // later transforms apply first
        pos = close + 1;
    }
    return result;
}

std::vector<Point> parsePoints(std::string_view text)
{
    std::vector<Point> points;
    NumberReader r(text);
    float x, y;
    while (r.number(x) && r.number(y))
        points.push_back({ x, y });
    return points;
}

Transform viewBoxTransform(const Element& e, float width, float height)
{
    auto box = viewBox(e);
    if (!box || (*box)[2] <= 0 || (*box)[3] <= 0)
        return {};
    auto [minX, minY, boxWidth, boxHeight] = *box;
    std::string aspect = lowercase(e.getAttribute("preserveaspectratio") ? *e.getAttribute("preserveaspectratio") : "xMidYMid meet");
    Transform origin = Transform::translate(-minX, -minY);
    if (aspect.starts_with("none"))
        return origin.then(Transform::scaling(width / boxWidth, height / boxHeight));
    bool slice = aspect.find("slice") != std::string::npos;
    float scale = slice ? std::max(width / boxWidth, height / boxHeight) : std::min(width / boxWidth, height / boxHeight);
    float freeX = width - boxWidth * scale, freeY = height - boxHeight * scale;
    float tx = aspect.find("xmin") != std::string::npos ? 0 : aspect.find("xmax") != std::string::npos ? freeX : freeX / 2;
    float ty = aspect.find("ymin") != std::string::npos ? 0 : aspect.find("ymax") != std::string::npos ? freeY : freeY / 2;
    return origin.then(Transform::scaling(scale, scale)).then(Transform::translate(tx, ty));
}

struct State {
    Transform transform;
    std::string fill = "black";
    std::string stroke = "none";
    float strokeWidth = 1;
    float fillOpacity = 1, strokeOpacity = 1;
    gfx::FillRule fillRule = gfx::FillRule::NonZero;
    gfx::LineCap lineCap = gfx::LineCap::Butt;
    gfx::Color color;          // currentColor
    float viewportWidth = 300, viewportHeight = 150;
};

class Renderer {
public:
    Renderer(const css::StyledNode& root, gfx::Canvas& canvas) : m_canvas(canvas) { index(root); }

    void renderViewport(const css::StyledNode& svg, float width, float height, State state)
    {
        const Element& e = element(svg);
        state.transform = viewBoxTransform(e, width, height).then(state.transform);
        if (auto box = viewBox(e)) {
            state.viewportWidth = (*box)[2];
            state.viewportHeight = (*box)[3];
        } else {
            state.viewportWidth = width;
            state.viewportHeight = height;
        }
        applyPresentation(svg, state);
        renderChildren(svg, state, 0);
    }

private:
    static const Element& element(const css::StyledNode& n) { return static_cast<const Element&>(*n.node); }

    void index(const css::StyledNode& n)
    {
        if (n.node->isElement()) {
            if (const std::string* id = element(n).getAttribute("id"))
                m_ids.emplace(*id, &n);
        }
        for (const auto& child : n.children)
            index(*child);
    }

    // A property from CSS (set on this element) or its presentation attribute.
    std::optional<std::string> property(const css::StyledNode& n, std::string_view name) const
    {
        if (const std::string* css = n.style.get(name); css && !css->empty())
            return *css;
        if (const std::string* attribute = element(n).getAttribute(name))
            return *attribute;
        return std::nullopt;
    }

    float length(std::string_view value, float reference) const
    {
        float n = 0;
        auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), n);
        if (error != std::errc())
            return 0;
        return std::string_view(end, static_cast<size_t>(value.data() + value.size() - end)).starts_with("%") ? n * reference / 100 : n;
    }

    float attributeLength(const css::StyledNode& n, std::string_view name, float reference) const
    {
        const std::string* v = element(n).getAttribute(name);
        return v ? length(*v, reference) : 0;
    }

    void applyPresentation(const css::StyledNode& n, State& state) const
    {
        if (const std::string* color = n.style.get("color")) {
            if (auto c = paint::parseColor(*color, state.color))
                state.color = *c;
        }
        if (auto v = property(n, "fill"))
            state.fill = *v;
        if (auto v = property(n, "stroke"))
            state.stroke = *v;
        if (auto v = property(n, "stroke-width"))
            state.strokeWidth = length(*v, std::hypot(state.viewportWidth, state.viewportHeight) / std::sqrt(2.f));
        if (auto v = property(n, "fill-rule"))
            state.fillRule = *v == "evenodd" ? gfx::FillRule::EvenOdd : gfx::FillRule::NonZero;
        if (auto v = property(n, "stroke-linecap"))
            state.lineCap = *v == "round" ? gfx::LineCap::Round : *v == "square" ? gfx::LineCap::Square : gfx::LineCap::Butt;
        auto opacity = [&](std::string_view name) {
            float o = 1;
            if (auto v = property(n, name))
                std::from_chars(v->data(), v->data() + v->size(), o);
            return std::clamp(o, 0.f, 1.f);
        };
        float group = opacity("opacity"); // approximated per shape
        state.fillOpacity *= opacity("fill-opacity") * group;
        state.strokeOpacity *= opacity("stroke-opacity") * group;
        if (const std::string* t = element(n).getAttribute("transform"))
            state.transform = parseTransform(*t).then(state.transform);
    }

    // fill/stroke value -> color: none, currentColor, a color, or url(#gradient).
    std::optional<gfx::Color> paintColor(std::string_view value, const State& state, float opacity) const
    {
        std::string v = lowercase(value);
        while (!v.empty() && v.back() == ' ')
            v.pop_back();
        std::optional<gfx::Color> color;
        if (v == "none" || v.empty()) {
            return std::nullopt;
        } else if (v.starts_with("url(")) {
            // Gradients and patterns: use the first gradient stop's color.
            size_t hash = v.find('#'), close = v.find(')');
            if (hash != std::string::npos && close != std::string::npos) {
                std::string id(value.substr(hash + 1, close - hash - 1));
                if (auto it = m_ids.find(id); it != m_ids.end())
                    color = firstStopColor(*it->second, state);
            }
            if (!color && close + 1 < v.size()) // fallback: url(#a) red
                color = paint::parseColor(std::string_view(v).substr(close + 1), state.color);
        } else {
            color = paint::parseColor(v, state.color);
        }
        if (color)
            color->a = static_cast<uint8_t>(std::lround(static_cast<float>(color->a) * opacity));
        return color;
    }

    std::optional<gfx::Color> firstStopColor(const css::StyledNode& gradient, const State& state) const
    {
        for (const auto& child : gradient.children) {
            if (!child->node->isElement() || element(*child).tagName() != "stop")
                continue;
            std::string stop = property(*child, "stop-color").value_or("black");
            auto color = paint::parseColor(stop, state.color);
            if (color) {
                float o = 1;
                if (auto v = property(*child, "stop-opacity"))
                    std::from_chars(v->data(), v->data() + v->size(), o);
                color->a = static_cast<uint8_t>(std::lround(static_cast<float>(color->a) * std::clamp(o, 0.f, 1.f)));
            }
            return color;
        }
        // xlink:href to another gradient
        const std::string* href = element(gradient).getAttribute("href");
        if (!href)
            href = element(gradient).getAttribute("xlink:href");
        if (href && href->starts_with('#')) {
            if (auto it = m_ids.find(href->substr(1)); it != m_ids.end() && it->second != &gradient)
                return firstStopColor(*it->second, state);
        }
        return std::nullopt;
    }

    void paintPath(const gfx::Path& path, const State& state)
    {
        if (path.empty())
            return;
        if (auto fill = paintColor(state.fill, state, state.fillOpacity); fill && fill->a > 0)
            gfx::fillPolygons(m_canvas, path.flatten(state.transform), state.fillRule, *fill);
        if (auto stroke = paintColor(state.stroke, state, state.strokeOpacity); stroke && stroke->a > 0 && state.strokeWidth > 0) {
            float width = state.strokeWidth * state.transform.scale();
            gfx::fillPolygons(m_canvas, gfx::strokeOutline(path.flatten(state.transform), width, state.lineCap), gfx::FillRule::NonZero, *stroke);
        }
    }

    void renderChildren(const css::StyledNode& n, const State& state, int depth)
    {
        for (const auto& child : n.children) {
            if (child->node->isElement())
                renderNode(*child, state, depth + 1);
        }
    }

    void renderNode(const css::StyledNode& n, State state, int depth)
    {
        if (depth > 64)
            return; // runaway <use> recursion
        const Element& e = element(n);
        const std::string& tag = e.tagName();
        if (const std::string* display = e.getAttribute("display"); display && *display == "none")
            return;
        if (const std::string* visibility = n.style.get("visibility"); visibility && *visibility == "hidden")
            return;
        applyPresentation(n, state);
        float vw = state.viewportWidth, vh = state.viewportHeight, diagonal = std::hypot(vw, vh) / std::sqrt(2.f);
        auto attr = [&](std::string_view name, float reference) { return attributeLength(n, name, reference); };

        if (tag == "g" || tag == "a" || tag == "switch") {
            renderChildren(n, state, depth);
        } else if (tag == "svg") {
            float x = attr("x", vw), y = attr("y", vh);
            float w = e.hasAttribute("width") ? attr("width", vw) : vw, h = e.hasAttribute("height") ? attr("height", vh) : vh;
            state.transform = Transform::translate(x, y).then(state.transform);
            renderViewport(n, w, h, state);
        } else if (tag == "use") {
            const std::string* href = e.getAttribute("href");
            if (!href)
                href = e.getAttribute("xlink:href");
            if (!href || !href->starts_with('#'))
                return;
            auto it = m_ids.find(href->substr(1));
            if (it == m_ids.end())
                return;
            state.transform = Transform::translate(attr("x", vw), attr("y", vh)).then(state.transform);
            const css::StyledNode& target = *it->second;
            if (element(target).tagName() == "symbol") {
                float w = e.hasAttribute("width") ? attr("width", vw) : vw, h = e.hasAttribute("height") ? attr("height", vh) : vh;
                renderViewport(target, w, h, state);
            } else {
                renderNode(target, state, depth + 1);
            }
        } else if (tag == "path") {
            if (const std::string* d = e.getAttribute("d"))
                paintPath(parsePathData(*d), state);
        } else if (tag == "rect") {
            float x = attr("x", vw), y = attr("y", vh), w = attr("width", vw), h = attr("height", vh);
            if (w <= 0 || h <= 0)
                return;
            float rx = e.hasAttribute("rx") ? attr("rx", vw) : -1, ry = e.hasAttribute("ry") ? attr("ry", vh) : -1;
            if (rx < 0)
                rx = std::max(ry, 0.f);
            if (ry < 0)
                ry = rx;
            rx = std::min(rx, w / 2);
            ry = std::min(ry, h / 2);
            gfx::Path p;
            if (rx > 0 && ry > 0) {
                p.moveTo({ x + rx, y });
                p.lineTo({ x + w - rx, y });
                p.arcTo(rx, ry, 0, false, true, { x + w, y + ry });
                p.lineTo({ x + w, y + h - ry });
                p.arcTo(rx, ry, 0, false, true, { x + w - rx, y + h });
                p.lineTo({ x + rx, y + h });
                p.arcTo(rx, ry, 0, false, true, { x, y + h - ry });
                p.lineTo({ x, y + ry });
                p.arcTo(rx, ry, 0, false, true, { x + rx, y });
            } else {
                p.moveTo({ x, y });
                p.lineTo({ x + w, y });
                p.lineTo({ x + w, y + h });
                p.lineTo({ x, y + h });
            }
            p.close();
            paintPath(p, state);
        } else if (tag == "circle" || tag == "ellipse") {
            float cx = attr("cx", vw), cy = attr("cy", vh);
            float rx = tag == "circle" ? attr("r", diagonal) : attr("rx", vw);
            float ry = tag == "circle" ? rx : attr("ry", vh);
            if (rx <= 0 || ry <= 0)
                return;
            gfx::Path p;
            p.moveTo({ cx + rx, cy });
            p.arcTo(rx, ry, 0, false, true, { cx - rx, cy });
            p.arcTo(rx, ry, 0, false, true, { cx + rx, cy });
            p.close();
            paintPath(p, state);
        } else if (tag == "line") {
            gfx::Path p;
            p.moveTo({ attr("x1", vw), attr("y1", vh) });
            p.lineTo({ attr("x2", vw), attr("y2", vh) });
            State lineState = state;
            lineState.fill = "none";
            paintPath(p, lineState);
        } else if (tag == "polyline" || tag == "polygon") {
            const std::string* points = e.getAttribute("points");
            auto pts = points ? parsePoints(*points) : std::vector<Point> {};
            if (pts.size() < 2)
                return;
            gfx::Path p;
            p.moveTo(pts[0]);
            for (size_t i = 1; i < pts.size(); ++i)
                p.lineTo(pts[i]);
            if (tag == "polygon")
                p.close();
            paintPath(p, state);
        }
        // defs, symbol, clipPath, mask, gradients, title, text...: not drawn directly
    }

    gfx::Canvas& m_canvas;
    std::unordered_map<std::string, const css::StyledNode*> m_ids;
};

// An SVG file used as an image, kept as a document so it can be re-rendered
// at whatever size it's displayed.
class SvgFile final : public gfx::VectorSource {
public:
    std::unique_ptr<dom::Document> document;
    std::unique_ptr<css::StyledNode> styled;
    const css::StyledNode* svg = nullptr;

    gfx::Image render(int width, int height) const override { return svg::render(*svg, width, height, { 0, 0, 0, 255 }); }
};

const css::StyledNode* findSvg(const css::StyledNode& n)
{
    if (n.node->isElement() && static_cast<const Element&>(*n.node).tagName() == "svg")
        return &n;
    for (const auto& child : n.children) {
        if (auto found = findSvg(*child))
            return found;
    }
    return nullptr;
}

void collectStyles(const dom::Node& node, css::StyleResolver& resolver)
{
    if (node.isElement() && static_cast<const Element&>(node).tagName() == "style") {
        std::string text;
        for (const auto& child : node.children()) {
            if (child->isText())
                text += static_cast<const dom::Text&>(*child).data();
        }
        resolver.addStylesheet(css::parseStylesheet(text));
    }
    for (const auto& child : node.children())
        collectStyles(*child, resolver);
}

} // namespace

std::optional<std::array<float, 4>> viewBox(const Element& svg)
{
    const std::string* v = svg.getAttribute("viewbox");
    if (!v)
        return std::nullopt;
    NumberReader r(*v);
    std::array<float, 4> box {};
    for (float& n : box) {
        if (!r.number(n))
            return std::nullopt;
    }
    return box;
}

std::pair<float, float> naturalSize(const Element& svg)
{
    auto number = [&](std::string_view name) -> std::optional<float> {
        const std::string* v = svg.getAttribute(name);
        float n = 0;
        if (!v || std::from_chars(v->data(), v->data() + v->size(), n).ec != std::errc() || v->ends_with('%'))
            return std::nullopt;
        return n;
    };
    auto w = number("width"), h = number("height");
    auto box = viewBox(svg);
    float ratio = box && (*box)[3] > 0 ? (*box)[2] / (*box)[3] : 2.f;
    if (w && h)
        return { *w, *h };
    if (w)
        return { *w, *w / ratio };
    if (h)
        return { *h * ratio, *h };
    if (box)
        return { (*box)[2], (*box)[3] };
    return { 300, 150 };
}

gfx::Image render(const css::StyledNode& svg, int width, int height, gfx::Color currentColor)
{
    width = std::clamp(width, 1, 8192);
    height = std::clamp(height, 1, 8192);
    gfx::Canvas canvas(width, height);
    canvas.enableAlpha();
    canvas.clear({ 0, 0, 0, 0 });
    State state;
    state.color = currentColor;
    Renderer(svg, canvas).renderViewport(svg, static_cast<float>(width), static_cast<float>(height), state);
    gfx::Image image { width, height, {} };
    image.pixels.assign(canvas.pixels(), canvas.pixels() + static_cast<size_t>(width) * height);
    return image;
}

bool looksLikeSvg(std::string_view bytes)
{
    std::string head = lowercase(bytes.substr(0, 1024));
    return head.find("<svg") != std::string::npos;
}

std::shared_ptr<const gfx::Image> decodeSvgImage(std::string_view bytes)
{
    auto file = std::make_shared<SvgFile>();
    file->document = html::Parser(bytes).parse();
    css::StyleResolver resolver;
    collectStyles(*file->document, resolver);
    file->styled = resolver.resolve(*file->document);
    file->svg = file->styled ? findSvg(*file->styled) : nullptr;
    if (!file->svg)
        return nullptr;

    auto [width, height] = naturalSize(static_cast<const Element&>(*file->svg->node));
    int w = std::clamp(static_cast<int>(std::lround(width)), 1, 4096);
    int h = std::clamp(static_cast<int>(std::lround(height)), 1, 4096);
    auto image = std::make_shared<gfx::Image>(file->render(w, h));
    image->vector = std::move(file);
    return image;
}

} // namespace talon::svg
