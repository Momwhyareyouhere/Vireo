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
    // Line goes from (x, y) to (x2, y2), `width` thick.
    enum class Kind { Rect, Text, Disc, Circle, Image, PushClip, PopClip, Line };

    Kind kind = Kind::Rect;
    float x = 0, y = 0, width = 0, height = 0; // Disc/Circle: center (x, y), radius = width, stroke = height
    gfx::Color color;
    std::string text;
    const layout::Font* font = nullptr;
    float baseline = 0;
    float x2 = 0, y2 = 0;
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

// What a form control shows right now (its value lives in the page, not the DOM).
struct ControlView {
    std::string text;         // the value, the selected option, or a button's label
    bool placeholder = false; // `text` is the placeholder (shown grayed)
    bool checked = false;     // checkboxes and radio buttons
    bool focused = false;
    size_t caret = 0;         // byte offset into `text`, when focused
};

class ControlSource {
public:
    virtual ~ControlSource() = default;
    virtual std::optional<ControlView> view(const dom::Element& control) const = 0;
    virtual bool isFocused(const dom::Element& control) const = 0;
};

DisplayList buildDisplayList(const layout::LayoutBox& root, layout::FontProvider& fonts, const layout::ImageSource* images = nullptr,
                             const ControlSource* controls = nullptr);

// Draws the list onto `canvas`, with page point (0, 0) at (offsetX, offsetY).
// Items of position: fixed boxes use fixedOffsetY instead (no scrolling).
void rasterize(const DisplayList& list, gfx::Canvas& canvas, float offsetX, float offsetY,
               std::optional<float> fixedOffsetY = std::nullopt);

} // namespace talon::paint
