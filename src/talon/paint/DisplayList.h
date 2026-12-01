#pragma once

#include <array>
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
    // RoundRect: a filled rect with corner `radii`. RoundBorder: the ring
    // between that and the inner rect (inner*, innerRadii). Shadow: a
    // rounded rect blurred by `blur`.
    enum class Kind { Rect, Text, Disc, Circle, Image, PushClip, PopClip, Line, RoundRect, RoundBorder, Shadow };

    Kind kind = Kind::Rect;
    float x = 0, y = 0, width = 0, height = 0; // Disc/Circle: center (x, y), radius = width, stroke = height
    gfx::Color color;
    std::string text;
    const layout::Font* font = nullptr;
    float baseline = 0;
    float x2 = 0, y2 = 0;
    float letterSpacing = 0, wordSpacing = 0; // Text
    bool fixed = false;
    int sticky = -1; // index into DisplayList::sticky for position: sticky content

    // Image: drawn at (x, y) in tiles of tileWidth x tileHeight, repeated as
    // asked and clipped to the clip rect.
    std::shared_ptr<const gfx::Image> image;
    mutable std::shared_ptr<const gfx::Image> scaled; // cache of `image` at tile size
    float tileWidth = 0, tileHeight = 0;
    bool repeatX = false, repeatY = false;
    float clipX = 0, clipY = 0, clipWidth = 0, clipHeight = 0;

    // Rounded shapes: radii are top-left x, y, top-right x, y, bottom-right
    // x, y, bottom-left x, y.
    std::array<float, 8> radii {};
    std::array<float, 8> innerRadii {};
    float innerX = 0, innerY = 0, innerWidth = 0, innerHeight = 0;
    float blur = 0;
    // Image: rounded off to the rect mask* with `radii` (img border-radius,
    // or a rounded overflow: hidden box around it).
    bool rounded = false;
    float maskX = 0, maskY = 0, maskWidth = 0, maskHeight = 0;
    // Shadow: the blurred mask, computed once and kept.
    mutable std::shared_ptr<const std::vector<uint8_t>> shadowMask;
    mutable int shadowWidth = 0, shadowHeight = 0, shadowPad = 0;
};

// Everything needed to draw a page, in painting order. Built once per
// layout; scrolling only re-runs rasterize() with a different offset.
// A position: sticky box: it stays `top` px below the top of the viewport
// while scrolling, but never leaves its containing block.
struct StickyGroup {
    float top = 0;        // the sticky offset
    float normalTop = 0;  // where the box is without scrolling
    float height = 0;     // the box's margin box height
    float limitBottom = 0; // its containing block's bottom
};

struct DisplayList {
    gfx::Color background { 255, 255, 255, 255 };
    std::vector<DisplayItem> items;
    std::vector<StickyGroup> sticky;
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
// The list drawn `factor` times bigger (page zoom, high-DPI screens): all
// geometry scaled, text in fonts of the bigger size so it stays sharp.
DisplayList scaleDisplayList(const DisplayList& list, float factor);

void rasterize(const DisplayList& list, gfx::Canvas& canvas, float offsetX, float offsetY,
               std::optional<float> fixedOffsetY = std::nullopt);

} // namespace talon::paint
