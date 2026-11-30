#pragma once

#include <memory>
#include <string_view>

#include "talon/gfx/Image.h"

namespace talon::paint {

// A CSS gradient (linear-gradient, radial-gradient and their repeating-
// and -webkit- forms) as an image with no natural size (width and height
// are 0) that renders itself at whatever size it's drawn. nullptr if the
// value isn't a gradient we understand.
std::shared_ptr<const gfx::Image> gradientImage(std::string_view cssValue);

} // namespace talon::paint
