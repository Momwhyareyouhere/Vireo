#include "talon/gfx/Path.h"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace talon::gfx {

namespace {

constexpr float kPi = std::numbers::pi_v<float>;

float radians(float degrees) { return degrees * kPi / 180; }

float distance(Point a, Point b) { return std::hypot(b.x - a.x, b.y - a.y); }

} // namespace

Transform Transform::then(const Transform& n) const
{
    return { n.a * a + n.c * b, n.b * a + n.d * b, n.a * c + n.c * d, n.b * c + n.d * d,
             n.a * e + n.c * f + n.e, n.b * e + n.d * f + n.f };
}

float Transform::scale() const { return std::sqrt(std::abs(a * d - b * c)); }

Transform Transform::rotate(float degrees)
{
    float r = radians(degrees), cs = std::cos(r), sn = std::sin(r);
    return { cs, sn, -sn, cs, 0, 0 };
}

Transform Transform::skewX(float degrees) { return { 1, 0, std::tan(radians(degrees)), 1, 0, 0 }; }
Transform Transform::skewY(float degrees) { return { 1, std::tan(radians(degrees)), 0, 1, 0, 0 }; }

void Path::moveTo(Point p)
{
    m_contours.push_back({ p, {}, false });
    m_current = p;
}

void Path::lineTo(Point p)
{
    if (m_contours.empty())
        moveTo(m_current);
    m_contours.back().segments.push_back({ Segment::Kind::Line, p, {}, {} });
    m_current = p;
}

void Path::quadTo(Point control, Point end)
{
    if (m_contours.empty())
        moveTo(m_current);
    m_contours.back().segments.push_back({ Segment::Kind::Quad, control, end, {} });
    m_current = end;
}

void Path::cubicTo(Point control1, Point control2, Point end)
{
    if (m_contours.empty())
        moveTo(m_current);
    m_contours.back().segments.push_back({ Segment::Kind::Cubic, control1, control2, end });
    m_current = end;
}

Path Path::roundedRect(float x, float y, float w, float h, const std::array<float, 8>& r)
{
    Path p;
    p.moveTo({ x + r[0], y });
    p.lineTo({ x + w - r[2], y });
    if (r[2] > 0 && r[3] > 0)
        p.arcTo(r[2], r[3], 0, false, true, { x + w, y + r[3] });
    p.lineTo({ x + w, y + h - r[5] });
    if (r[4] > 0 && r[5] > 0)
        p.arcTo(r[4], r[5], 0, false, true, { x + w - r[4], y + h });
    p.lineTo({ x + r[6], y + h });
    if (r[6] > 0 && r[7] > 0)
        p.arcTo(r[6], r[7], 0, false, true, { x, y + h - r[7] });
    p.lineTo({ x, y + r[1] });
    if (r[0] > 0 && r[1] > 0)
        p.arcTo(r[0], r[1], 0, false, true, { x + r[0], y });
    p.close();
    return p;
}

void Path::close()
{
    if (m_contours.empty())
        return;
    m_contours.back().closed = true;
    m_current = m_contours.back().start;
}

// Converts an SVG endpoint arc to cubic Béziers (SVG 1.1, appendix F.6).
void Path::arcTo(float rx, float ry, float rotationDegrees, bool largeArc, bool sweep, Point end)
{
    Point start = m_current;
    if (rx == 0 || ry == 0 || (start.x == end.x && start.y == end.y)) {
        lineTo(end);
        return;
    }
    rx = std::abs(rx);
    ry = std::abs(ry);
    float phi = radians(rotationDegrees), cs = std::cos(phi), sn = std::sin(phi);

    float dx = (start.x - end.x) / 2, dy = (start.y - end.y) / 2;
    float x1 = cs * dx + sn * dy, y1 = -sn * dx + cs * dy;
    float lambda = (x1 * x1) / (rx * rx) + (y1 * y1) / (ry * ry);
    if (lambda > 1) {
        rx *= std::sqrt(lambda);
        ry *= std::sqrt(lambda);
    }
    float numerator = rx * rx * ry * ry - rx * rx * y1 * y1 - ry * ry * x1 * x1;
    float denominator = rx * rx * y1 * y1 + ry * ry * x1 * x1;
    float factor = std::sqrt(std::max(0.f, numerator / denominator)) * (largeArc == sweep ? -1.f : 1.f);
    float cx1 = factor * rx * y1 / ry, cy1 = -factor * ry * x1 / rx;
    float cx = cs * cx1 - sn * cy1 + (start.x + end.x) / 2;
    float cy = sn * cx1 + cs * cy1 + (start.y + end.y) / 2;

    auto angle = [](float ux, float uy, float vx, float vy) {
        float a = std::atan2(ux * vy - uy * vx, ux * vx + uy * vy);
        return a;
    };
    float theta = angle(1, 0, (x1 - cx1) / rx, (y1 - cy1) / ry);
    float delta = angle((x1 - cx1) / rx, (y1 - cy1) / ry, (-x1 - cx1) / rx, (-y1 - cy1) / ry);
    if (!sweep && delta > 0)
        delta -= 2 * kPi;
    else if (sweep && delta < 0)
        delta += 2 * kPi;

    // Split into pieces of at most 90 degrees, each one cubic.
    int pieces = static_cast<int>(std::ceil(std::abs(delta) / (kPi / 2)));
    float step = delta / static_cast<float>(pieces);
    float k = 4.f / 3 * std::tan(step / 4);
    auto point = [&](float t) { return Point { cx + rx * std::cos(t) * cs - ry * std::sin(t) * sn, cy + rx * std::cos(t) * sn + ry * std::sin(t) * cs }; };
    auto derivative = [&](float t) { return Point { -rx * std::sin(t) * cs - ry * std::cos(t) * sn, -rx * std::sin(t) * sn + ry * std::cos(t) * cs }; };
    for (int i = 0; i < pieces; ++i) {
        float t0 = theta + step * static_cast<float>(i), t1 = t0 + step;
        Point p0 = point(t0), p1 = point(t1), d0 = derivative(t0), d1 = derivative(t1);
        cubicTo({ p0.x + k * d0.x, p0.y + k * d0.y }, { p1.x - k * d1.x, p1.y - k * d1.y }, i == pieces - 1 ? end : p1);
    }
}

std::vector<Path::Contour> Path::flatten(const Transform& t, float tolerance) const
{
    std::vector<Contour> out;
    for (const Subpath& sub : m_contours) {
        Contour contour;
        contour.closed = sub.closed;
        Point current = t.apply(sub.start);
        contour.points.push_back(current);
        for (const Segment& s : sub.segments) {
            if (s.kind == Segment::Kind::Line) {
                current = t.apply(s.p1);
                contour.points.push_back(current);
                continue;
            }
            Point p0 = current;
            Point c1 = t.apply(s.p1), c2 = t.apply(s.p2);
            Point p3 = s.kind == Segment::Kind::Cubic ? t.apply(s.p3) : c2;
            if (s.kind == Segment::Kind::Quad) {
                // A quadratic curve is a cubic with these two control points.
                Point control = c1;
                c1 = { p0.x + 2.f / 3 * (control.x - p0.x), p0.y + 2.f / 3 * (control.y - p0.y) };
                c2 = { p3.x + 2.f / 3 * (control.x - p3.x), p3.y + 2.f / 3 * (control.y - p3.y) };
            }
            float length = distance(p0, c1) + distance(c1, c2) + distance(c2, p3);
            int steps = std::clamp(static_cast<int>(std::sqrt(length / tolerance)), 2, 256);
            for (int i = 1; i <= steps; ++i) {
                float u = static_cast<float>(i) / static_cast<float>(steps), v = 1 - u;
                float b0 = v * v * v, b1 = 3 * v * v * u, b2 = 3 * v * u * u, b3 = u * u * u;
                contour.points.push_back({ b0 * p0.x + b1 * c1.x + b2 * c2.x + b3 * p3.x, b0 * p0.y + b1 * c1.y + b2 * c2.y + b3 * p3.y });
            }
            current = p3;
        }
        out.push_back(std::move(contour));
    }
    return out;
}

void fillPolygons(Canvas& canvas, const std::vector<Path::Contour>& polygons, FillRule rule, Color color)
{
    struct Edge {
        float x0, y0, x1, y1;
        int direction;
    };
    std::vector<Edge> edges;
    float minX = 1e30f, minY = 1e30f, maxX = -1e30f, maxY = -1e30f;
    for (const auto& polygon : polygons) {
        size_t n = polygon.points.size();
        if (n < 2)
            continue;
        for (size_t i = 0; i < n; ++i) {
            Point a = polygon.points[i], b = polygon.points[(i + 1) % n]; // fills are always closed
            minX = std::min(minX, a.x);
            maxX = std::max(maxX, a.x);
            minY = std::min(minY, a.y);
            maxY = std::max(maxY, a.y);
            if (a.y == b.y)
                continue;
            edges.push_back(a.y < b.y ? Edge { a.x, a.y, b.x, b.y, 1 } : Edge { b.x, b.y, a.x, a.y, -1 });
        }
    }
    if (edges.empty() || !std::isfinite(minX))
        return;

    int x0 = std::max(canvas.clipLeft(), static_cast<int>(std::floor(minX)));
    int x1 = std::min(canvas.clipRight(), static_cast<int>(std::ceil(maxX)) + 1);
    int y0 = std::max(canvas.clipTop(), static_cast<int>(std::floor(minY)));
    int y1 = std::min(canvas.clipBottom(), static_cast<int>(std::ceil(maxY)) + 1);
    if (x0 >= x1 || y0 >= y1)
        return;
    int width = x1 - x0;

    constexpr int kSamples = 4; // sub-scanlines per pixel row
    std::vector<float> coverage(static_cast<size_t>(width) + 2);
    std::vector<uint8_t> mask(static_cast<size_t>(width));
    std::vector<std::pair<float, int>> crossings;

    for (int y = y0; y < y1; ++y) {
        std::fill(coverage.begin(), coverage.end(), 0.f);
        for (int s = 0; s < kSamples; ++s) {
            float sy = static_cast<float>(y) + (static_cast<float>(s) + 0.5f) / kSamples;
            crossings.clear();
            for (const Edge& e : edges) {
                if (sy < e.y0 || sy >= e.y1)
                    continue;
                float x = e.x0 + (sy - e.y0) * (e.x1 - e.x0) / (e.y1 - e.y0);
                crossings.push_back({ x, e.direction });
            }
            std::sort(crossings.begin(), crossings.end());
            int winding = 0;
            for (size_t i = 0; i + 1 < crossings.size(); ++i) {
                winding += crossings[i].second;
                bool inside = rule == FillRule::NonZero ? winding != 0 : (winding & 1) != 0;
                if (!inside)
                    continue;
                // Add exact horizontal coverage of [a, b) to the row.
                float a = std::clamp(crossings[i].first - static_cast<float>(x0), 0.f, static_cast<float>(width));
                float b = std::clamp(crossings[i + 1].first - static_cast<float>(x0), 0.f, static_cast<float>(width));
                if (b <= a)
                    continue;
                int ia = static_cast<int>(a), ib = static_cast<int>(b);
                constexpr float w = 1.f / kSamples;
                if (ia == ib) {
                    coverage[static_cast<size_t>(ia)] += (b - a) * w;
                    continue;
                }
                coverage[static_cast<size_t>(ia)] += (static_cast<float>(ia + 1) - a) * w;
                for (int x = ia + 1; x < ib; ++x)
                    coverage[static_cast<size_t>(x)] += w;
                if (ib < width)
                    coverage[static_cast<size_t>(ib)] += (b - static_cast<float>(ib)) * w;
            }
        }
        for (int x = 0; x < width; ++x)
            mask[static_cast<size_t>(x)] = static_cast<uint8_t>(std::clamp(coverage[static_cast<size_t>(x)], 0.f, 1.f) * 255 + 0.5f);
        canvas.drawMask(x0, y, mask.data(), width, 1, width, color);
    }
}

std::vector<Path::Contour> strokeOutline(const std::vector<Path::Contour>& contours, float width, LineCap cap)
{
    std::vector<Path::Contour> out;
    float half = width / 2;
    auto counterClockwise = [](Path::Contour& c) {
        float area = 0;
        for (size_t i = 0; i < c.points.size(); ++i) {
            Point a = c.points[i], b = c.points[(i + 1) % c.points.size()];
            area += a.x * b.y - b.x * a.y;
        }
        if (area < 0)
            std::reverse(c.points.begin(), c.points.end());
    };
    auto disc = [&](Point center) {
        Path::Contour c;
        c.closed = true;
        int sides = std::clamp(static_cast<int>(half * 4), 8, 32);
        for (int i = 0; i < sides; ++i) {
            float t = 2 * kPi * static_cast<float>(i) / static_cast<float>(sides);
            c.points.push_back({ center.x + half * std::cos(t), center.y + half * std::sin(t) });
        }
        counterClockwise(c);
        out.push_back(std::move(c));
    };

    for (const auto& contour : contours) {
        std::vector<Point> pts;
        for (Point p : contour.points) {
            if (pts.empty() || distance(pts.back(), p) > 1e-4f)
                pts.push_back(p);
        }
        if (contour.closed && pts.size() > 2 && distance(pts.front(), pts.back()) > 1e-4f)
            pts.push_back(pts.front());
        if (pts.size() == 1 && cap == LineCap::Round)
            disc(pts[0]);

        for (size_t i = 0; i + 1 < pts.size(); ++i) {
            Point a = pts[i], b = pts[i + 1];
            float len = distance(a, b);
            float nx = -(b.y - a.y) / len * half, ny = (b.x - a.x) / len * half;
            float ex = 0, ey = 0;
            bool first = i == 0 && !contour.closed, last = i + 2 == pts.size() && !contour.closed;
            if (cap == LineCap::Square) {
                ex = (b.x - a.x) / len * half;
                ey = (b.y - a.y) / len * half;
            }
            Point a2 = first ? Point { a.x - ex, a.y - ey } : a;
            Point b2 = last ? Point { b.x + ex, b.y + ey } : b;
            Path::Contour quad;
            quad.closed = true;
            quad.points = { { a2.x + nx, a2.y + ny }, { b2.x + nx, b2.y + ny }, { b2.x - nx, b2.y - ny }, { a2.x - nx, a2.y - ny } };
            counterClockwise(quad);
            out.push_back(std::move(quad));
            // Round joins (and round caps at the ends of open paths).
            if (i + 2 < pts.size() || contour.closed || cap == LineCap::Round)
                disc(b);
            if (i == 0 && cap == LineCap::Round && !contour.closed)
                disc(a);
        }
    }
    return out;
}

} // namespace talon::gfx
