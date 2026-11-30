#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

namespace talon::gfx {

struct Image;

// Something that can draw itself at any size (an SVG).
struct VectorSource {
    virtual ~VectorSource() = default;
    virtual Image render(int width, int height) const = 0;
};

// A decoded bitmap. Pixels are 0xAARRGGBB, not premultiplied.
struct Image {
    Image() = default;
    Image(int w, int h, std::vector<uint32_t> p = {}) : width(w), height(h), pixels(std::move(p)) {}

    int width = 0;
    int height = 0;
    std::vector<uint32_t> pixels;
    // Set for vector images: draw by rendering at the target size instead
    // of scaling the pixels, so they stay sharp.
    std::shared_ptr<const VectorSource> vector;
};

// Decodes PNG, JPEG, GIF (first frame) or WebP, detected from the bytes.
// Refuses images larger than 16384 px on a side or 40 megapixels.
std::optional<Image> decodeImage(std::string_view bytes);

// Resamples to a new size: box filter when shrinking, bilinear when growing,
// in premultiplied alpha so transparent edges don't turn dark.
Image scaleImage(const Image& source, int width, int height);

} // namespace talon::gfx
