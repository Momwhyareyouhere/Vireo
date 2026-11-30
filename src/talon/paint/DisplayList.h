#pragma once

#include <string>
#include <vector>

#include "talon/gfx/Canvas.h"
#include "talon/layout/Layout.h"

namespace talon::paint {

// One drawing command, in page coordinates.
struct DisplayItem {
    enum class Kind { Rect, Text, Disc, Circle };

    Kind kind = Kind::Rect;
    float x = 0, y = 0, width = 0, height = 0; // Disc/Circle: center (x, y), radius = width, stroke = height
    gfx::Color color;
    std::string text;
    const layout::Font* font = nullptr;
    float baseline = 0;
};

// Everything needed to draw a page, in painting order. Built once per
// layout; scrolling only re-runs rasterize() with a different offset.
struct DisplayList {
    gfx::Color background { 255, 255, 255, 255 };
    std::vector<DisplayItem> items;
    float width = 0;
    float height = 0;
};

DisplayList buildDisplayList(const layout::LayoutBox& root, layout::FontProvider& fonts);

// Draws the list onto `canvas`, with page point (0, 0) at (offsetX, offsetY).
void rasterize(const DisplayList& list, gfx::Canvas& canvas, float offsetX, float offsetY);

} // namespace talon::paint
