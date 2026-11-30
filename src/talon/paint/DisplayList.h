#pragma once

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "talon/gfx/Canvas.h"
#include "talon/layout/Layout.h"

namespace talon::paint {

// One drawing command, in page coordinates.
struct DisplayItem {
    // PushClip/PopClip bracket the items an overflow: hidden box clips.
    enum class Kind { Rect, Text, Disc, Circle, Image, PushClip, PopClip };

    Kind kind = Kind::Rect;
    float x = 0, y = 0, width = 0, height = 0; // Disc/Circle: center (x, y), radius = width, stroke = height
    gfx::Color color;
    std::string text;
    const layout::Font* font = nullptr;
    float baseline = 0;
    bool fixed = false; // part of a position: fixed box: doesn't scroll

    // Image: drawn at (x, y) in tiles of tileWidth x tileHeight, repeated as
    // asked and clipped to the clip rect.
    std::shared_ptr<const gfx::Image> image;
    mutable std::shared_ptr<const gfx::Image> scaled; // cache of `image` at tile size
    float tileWidth = 0, tileHeight = 0;
    bool repeatX = false, repeatY = false;
    float clipX = 0, clipY = 0, clipWidth = 0, clipHeight = 0;
};

// Everything needed to draw a page, in painting order. Built once per
// layout; scrolling only re-runs rasterize() with a different offset.
struct DisplayList {
    gfx::Color background { 255, 255, 255, 255 };
    std::vector<DisplayItem> items;
    float width = 0;
    float height = 0;
};

DisplayList buildDisplayList(const layout::LayoutBox& root, layout::FontProvider& fonts, const layout::ImageSource* images = nullptr);

// Draws the list onto `canvas`, with page point (0, 0) at (offsetX, offsetY).
// Items of position: fixed boxes use fixedOffsetY instead (no scrolling).
void rasterize(const DisplayList& list, gfx::Canvas& canvas, float offsetX, float offsetY,
               std::optional<float> fixedOffsetY = std::nullopt);

} // namespace talon::paint
