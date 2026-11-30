#pragma once

#include <array>
#include <vector>

#include "talon/gfx/Canvas.h"

namespace talon::gfx {

struct Point {
    float x = 0, y = 0;
};

// A 2D affine transform: x' = a*x + c*y + e, y' = b*x + d*y + f.
struct Transform {
    float a = 1, b = 0, c = 0, d = 1, e = 0, f = 0;

    Point apply(Point p) const { return { a * p.x + c * p.y + e, b * p.x + d * p.y + f }; }
    Transform then(const Transform& next) const; // this first, then next
    float scale() const;                         // rough uniform scale factor

    static Transform translate(float x, float y) { return { 1, 0, 0, 1, x, y }; }
    static Transform scaling(float x, float y) { return { x, 0, 0, y, 0, 0 }; }
    static Transform rotate(float degrees);
    static Transform skewX(float degrees);
    static Transform skewY(float degrees);
};

// A path made of subpaths of lines and curves, in user coordinates.
class Path {
public:
    void moveTo(Point p);
    void lineTo(Point p);
    void quadTo(Point control, Point end);
    void cubicTo(Point control1, Point control2, Point end);
    // SVG elliptical arc to `end`.
    void arcTo(float rx, float ry, float rotationDegrees, bool largeArc, bool sweep, Point end);
    void close();

    // A rectangle with rounded corners. radii: top-left x, y, top-right x, y,
    // bottom-right x, y, bottom-left x, y.
    static Path roundedRect(float x, float y, float width, float height, const std::array<float, 8>& radii);

    Point current() const { return m_current; }
    bool empty() const { return m_contours.empty(); }

    struct Contour {
        std::vector<Point> points;
        bool closed = false;
    };

    // Curves turned into line segments, after `transform` (device pixels).
    std::vector<Contour> flatten(const Transform& transform, float tolerance = 0.25f) const;

private:
    struct Segment {
        enum class Kind { Line, Quad, Cubic };
        Kind kind;
        Point p1, p2, p3;
    };
    struct Subpath {
        Point start;
        std::vector<Segment> segments;
        bool closed = false;
    };
    std::vector<Subpath> m_contours;
    Point m_current;
};

enum class FillRule { NonZero, EvenOdd };
enum class LineCap { Butt, Round, Square };

// Fills polygons (device coordinates) onto the canvas with anti-aliasing.
void fillPolygons(Canvas& canvas, const std::vector<Path::Contour>& polygons, FillRule rule, Color color);

// The outline of a stroke as polygons to fill with the non-zero rule.
std::vector<Path::Contour> strokeOutline(const std::vector<Path::Contour>& contours, float width, LineCap cap);

} // namespace talon::gfx
