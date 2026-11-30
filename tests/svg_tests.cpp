#include <cstdio>
#include <string>

#include "Test.h"
#include "talon/Page.h"
#include "talon/css/StyleResolver.h"
#include "talon/html/Parser.h"
#include "talon/svg/Svg.h"

using namespace talon;
using test::expect;
using test::expectEqual;

namespace {

const css::StyledNode* findSvg(const css::StyledNode& n)
{
    if (n.node->isElement() && static_cast<const dom::Element&>(*n.node).tagName() == "svg")
        return &n;
    for (const auto& child : n.children) {
        if (auto found = findSvg(*child))
            return found;
    }
    return nullptr;
}

// Renders the first <svg> in `html` at the given size.
gfx::Image render(std::string_view html, int width, int height, std::string_view css = "", gfx::Color color = { 0, 0, 0, 255 })
{
    auto document = html::Parser(html).parse();
    css::StyleResolver resolver;
    resolver.addStylesheet(css::parseStylesheet(css));
    auto styled = resolver.resolve(*document);
    const css::StyledNode* svg = styled ? findSvg(*styled) : nullptr;
    if (!svg)
        return {};
    return svg::render(*svg, width, height, color);
}

std::string pixel(const gfx::Image& image, int x, int y)
{
    if (x < 0 || y < 0 || x >= image.width || y >= image.height)
        return "<outside>";
    uint32_t p = image.pixels[static_cast<size_t>(y) * image.width + x];
    if ((p >> 24) == 0)
        return "transparent";
    char buffer[16];
    std::snprintf(buffer, sizeof buffer, "%08X", p);
    return buffer;
}

} // namespace

int main()
{
    const char* red = "FFFF0000";

    auto rect = render("<svg width=10 height=10><rect width=10 height=10 fill=red /></svg>", 10, 10);
    expectEqual("rect fills", pixel(rect, 5, 5), red);
    auto half = render("<svg width=10 height=10><rect x=5 width=5 height=10 fill=red /></svg>", 10, 10);
    expectEqual("background stays transparent", pixel(half, 2, 5), "transparent");
    expectEqual("default fill is black", pixel(render("<svg><rect width=10 height=10 /></svg>", 10, 10), 5, 5), "FF000000");

    auto scaled = render("<svg viewBox='0 0 10 10'><rect width=5 height=5 fill=red /></svg>", 20, 20);
    expectEqual("viewBox scales up", pixel(scaled, 8, 8), red);
    expectEqual("viewBox: outside the rect", pixel(scaled, 12, 12), "transparent");
    auto letterbox = render("<svg viewBox='0 0 10 10'><rect width=10 height=10 fill=red /></svg>", 20, 10);
    expectEqual("xMidYMid meet centers", pixel(letterbox, 10, 5), red);
    expectEqual("meet leaves the sides empty", pixel(letterbox, 2, 5), "transparent");

    expectEqual("path with relative commands", pixel(render("<svg><path d='M0 0h10v10H0z' fill=lime /></svg>", 10, 10), 5, 5), "FF00FF00");
    expectEqual("packed numbers", pixel(render("<svg><path d='M0,0L10,0 10,10-0,10z' fill=red /></svg>", 10, 10), 5, 5), red);
    auto circle = render("<svg><circle cx=5 cy=5 r=4 fill=red /></svg>", 10, 10);
    expectEqual("circle center", pixel(circle, 5, 5), red);
    expectEqual("circle corner empty", pixel(circle, 0, 0), "transparent");
    auto hole = render("<svg><path fill-rule=evenodd d='M0 0h10v10H0z M3 3h4v4H3z' /></svg>", 10, 10);
    expectEqual("evenodd leaves a hole", pixel(hole, 5, 5), "transparent");
    expectEqual("evenodd keeps the ring", pixel(hole, 1, 1), "FF000000");
    auto line = render("<svg><line x1=0 y1=5 x2=10 y2=5 stroke=red stroke-width=2 /></svg>", 10, 10);
    expectEqual("stroke", pixel(line, 5, 5), red);
    expectEqual("stroke width", pixel(line, 5, 1), "transparent");
    auto arc = render("<svg><path d='M0 5 A5 5 0 0 1 10 5 Z' fill=red /></svg>", 10, 10);
    expectEqual("arc: top half", pixel(arc, 5, 2), red);
    expectEqual("arc: not the bottom", pixel(arc, 5, 8), "transparent");
    auto curve = render("<svg><path d='M0 10 Q5 -10 10 10 Z' fill=red /></svg>", 10, 10);
    expectEqual("quadratic curve", pixel(curve, 5, 5), red);

    expectEqual("currentColor follows CSS color", pixel(render("<svg><rect width=10 height=10 fill=currentColor /></svg>", 10, 10, "svg{color:blue}"), 5, 5), "FF0000FF");
    auto moved = render("<svg><g transform='translate(5,0)'><rect width=5 height=10 fill=red /></g></svg>", 10, 10);
    expectEqual("group transform", pixel(moved, 7, 5), red);
    expectEqual("group transform: old spot empty", pixel(moved, 2, 5), "transparent");
    auto used = render("<svg><defs><rect id=r width=4 height=4 fill=red /></defs><use href=#r x=5 y=5 /></svg>", 10, 10);
    expectEqual("use", pixel(used, 6, 6), red);
    expectEqual("defs aren't drawn", pixel(used, 1, 1), "transparent");
    auto siblings = render("<svg width=10 height=10><rect width=5 height=10 fill=red /><rect x=5 width=5 height=10 fill=blue /></svg>", 10, 10);
    expectEqual("self-closing tags inside svg", pixel(siblings, 7, 5), "FF0000FF");
    expectEqual("gradient falls back to its first stop",
                pixel(render("<svg><defs><linearGradient id=g><stop stop-color=lime /></linearGradient></defs><rect width=10 height=10 fill='url(#g)' /></svg>", 10, 10), 5, 5),
                "FF00FF00");
    expectEqual("CSS beats the fill attribute",
                pixel(render("<svg><rect class=x width=10 height=10 fill=blue /></svg>", 10, 10, ".x{fill:red}"), 5, 5), red);
    expectEqual("fill-opacity", pixel(render("<svg><rect width=10 height=10 fill=red fill-opacity=0.5 /></svg>", 10, 10), 5, 5), "80FF0000");

    // --- SVG files as images ---
    expect("looksLikeSvg", svg::looksLikeSvg("<?xml version='1.0'?>\n<svg xmlns='http://www.w3.org/2000/svg'>"));
    expect("not svg", !svg::looksLikeSvg("\x89PNG..."));
    auto file = svg::decodeSvgImage("<?xml version=\"1.0\"?><svg xmlns=\"http://www.w3.org/2000/svg\" width=\"20\" height=\"10\" viewBox=\"0 0 2 1\">"
                                    "<style>.a{fill:red}</style><rect class=\"a\" width=\"1\" height=\"1\" /></svg>");
    expect("svg file decodes", file != nullptr);
    if (file) {
        expectEqual("natural size", std::to_string(file->width) + "x" + std::to_string(file->height), "20x10");
        expectEqual("its own <style> applies", pixel(*file, 5, 5), red);
        expectEqual("right half empty", pixel(*file, 15, 5), "transparent");
        expect("keeps a vector source", file->vector != nullptr);
        if (file->vector) {
            auto big = file->vector->render(40, 20);
            expectEqual("re-renders sharply at a new size", pixel(big, 10, 10), red);
        }
    }
    expect("garbage isn't svg", !svg::decodeSvgImage("<html><p>nope</p></html>"));

    {
        auto doc = html::Parser("<svg id=a width=30 viewBox='0 0 3 1'></svg><svg id=b></svg>").parse();
        auto find = [&](std::string_view id) {
            const dom::Element* found = nullptr;
            auto walk = [&](auto& self, const dom::Node& n) -> void {
                if (n.isElement() && static_cast<const dom::Element&>(n).getAttribute("id") && *static_cast<const dom::Element&>(n).getAttribute("id") == id)
                    found = static_cast<const dom::Element*>(&n);
                for (const auto& c : n.children())
                    self(self, *c);
            };
            walk(walk, *doc);
            return found;
        };
        auto [w1, h1] = svg::naturalSize(*find("a"));
        expectEqual("width + viewBox ratio", std::to_string(static_cast<int>(w1)) + "x" + std::to_string(static_cast<int>(h1)), "30x10");
        auto [w2, h2] = svg::naturalSize(*find("b"));
        expectEqual("default 300x150", std::to_string(static_cast<int>(w2)) + "x" + std::to_string(static_cast<int>(h2)), "300x150");
    }

    return test::summary("svg");
}
