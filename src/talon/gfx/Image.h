#pragma once

#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

namespace talon::gfx {

// A decoded bitmap. Pixels are 0xAARRGGBB, not premultiplied.
struct Image {
    int width = 0;
    int height = 0;
    std::vector<uint32_t> pixels;
};

// Decodes PNG, JPEG, GIF (first frame) or WebP, detected from the bytes.
// Refuses images larger than 16384 px on a side or 40 megapixels.
std::optional<Image> decodeImage(std::string_view bytes);

// Resamples to a new size: box filter when shrinking, bilinear when growing,
// in premultiplied alpha so transparent edges don't turn dark.
Image scaleImage(const Image& source, int width, int height);

} // namespace talon::gfx
