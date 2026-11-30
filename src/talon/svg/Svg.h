#pragma once

#include <array>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>

#include "talon/css/StyleResolver.h"
#include "talon/gfx/Canvas.h"
#include "talon/gfx/Image.h"

namespace talon::svg {

// Renders an <svg> element and its (styled) contents into a transparent
// image of the given size. `currentColor` is the CSS color in effect.
gfx::Image render(const css::StyledNode& svg, int width, int height, gfx::Color currentColor);

// The viewBox attribute: min-x, min-y, width, height.
std::optional<std::array<float, 4>> viewBox(const dom::Element& svg);

// Size from width/height attributes, else the viewBox, else 300x150.
std::pair<float, float> naturalSize(const dom::Element& svg);

bool looksLikeSvg(std::string_view bytes);

// Decodes an SVG file into an image that re-renders sharply at any size
// (Image::vector). Returns nullptr if it isn't usable SVG.
std::shared_ptr<const gfx::Image> decodeSvgImage(std::string_view bytes);

} // namespace talon::svg
