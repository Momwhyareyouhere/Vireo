#pragma once

#include <optional>
#include <string_view>

#include "talon/gfx/Canvas.h"

namespace talon::paint {

// Parses a CSS color: named colors, #rgb[a], #rrggbb[aa], rgb[a](), hsl[a](),
// transparent, currentcolor and light-dark() (light value).
std::optional<gfx::Color> parseColor(std::string_view value, gfx::Color currentColor = { 0, 0, 0, 255 });

} // namespace talon::paint
