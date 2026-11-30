#include "talon/gfx/Image.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

#include <gif_lib.h>
#include <png.h>
#include <turbojpeg.h>
#include <webp/decode.h>

// The decoders below write B,G,R,A bytes, which read as 0xAARRGGBB on the
// little-endian machines Vireo targets (x86-64, ARM64).
static_assert(std::endian::native == std::endian::little, "BGRA byte order assumes little-endian");

namespace talon::gfx {

namespace {

constexpr int kMaxSide = 16384;
constexpr int64_t kMaxPixels = 40'000'000;

bool sizeOk(int64_t width, int64_t height)
{
    return width > 0 && height > 0 && width <= kMaxSide && height <= kMaxSide && width * height <= kMaxPixels;
}

std::optional<Image> decodePng(std::string_view bytes)
{
    png_image png {};
    png.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_memory(&png, bytes.data(), bytes.size()))
        return std::nullopt;
    if (!sizeOk(png.width, png.height)) {
        png_image_free(&png);
        return std::nullopt;
    }
    png.format = PNG_FORMAT_BGRA;
    Image image { static_cast<int>(png.width), static_cast<int>(png.height), {} };
    image.pixels.resize(static_cast<size_t>(image.width) * image.height);
    if (!png_image_finish_read(&png, nullptr, image.pixels.data(), 0, nullptr)) {
        png_image_free(&png);
        return std::nullopt;
    }
    return image;
}

std::optional<Image> decodeJpeg(std::string_view bytes)
{
    tjhandle handle = tj3Init(TJINIT_DECOMPRESS);
    if (!handle)
        return std::nullopt;
    auto data = reinterpret_cast<const unsigned char*>(bytes.data());
    std::optional<Image> result;
    if (tj3DecompressHeader(handle, data, bytes.size()) == 0) {
        int width = tj3Get(handle, TJPARAM_JPEGWIDTH);
        int height = tj3Get(handle, TJPARAM_JPEGHEIGHT);
        if (sizeOk(width, height)) {
            Image image { width, height, std::vector<uint32_t>(static_cast<size_t>(width) * height) };
            int rc = tj3Decompress8(handle, data, bytes.size(), reinterpret_cast<unsigned char*>(image.pixels.data()), 0, TJPF_BGRA);
            // Warnings (e.g. a truncated file) still produce a usable image.
            if (rc == 0 || tj3GetErrorCode(handle) == TJERR_WARNING)
                result = std::move(image);
        }
    }
    tj3Destroy(handle);
    return result;
}

struct GifReader {
    std::string_view bytes;
    size_t position = 0;
};

int readGif(GifFileType* gif, GifByteType* buffer, int length)
{
    auto* reader = static_cast<GifReader*>(gif->UserData);
    size_t count = std::min(static_cast<size_t>(std::max(length, 0)), reader->bytes.size() - reader->position);
    std::memcpy(buffer, reader->bytes.data() + reader->position, count);
    reader->position += count;
    return static_cast<int>(count);
}

std::optional<Image> decodeGif(std::string_view bytes)
{
    GifReader reader { bytes };
    int error = 0;
    GifFileType* gif = DGifOpen(&reader, readGif, &error);
    if (!gif)
        return std::nullopt;

    std::optional<Image> result;
    if (DGifSlurp(gif) == GIF_OK && gif->ImageCount > 0 && sizeOk(gif->SWidth, gif->SHeight)) {
        const SavedImage& frame = gif->SavedImages[0];
        const ColorMapObject* colors = frame.ImageDesc.ColorMap ? frame.ImageDesc.ColorMap : gif->SColorMap;
        if (colors) {
            int transparent = -1;
            GraphicsControlBlock control;
            if (DGifSavedExtensionToGCB(gif, 0, &control) == GIF_OK)
                transparent = control.TransparentColor;

            Image image { gif->SWidth, gif->SHeight, std::vector<uint32_t>(static_cast<size_t>(gif->SWidth) * gif->SHeight, 0) };
            const GifImageDesc& desc = frame.ImageDesc;
            for (int row = 0; row < desc.Height; ++row) {
                int y = desc.Top + row;
                if (y < 0 || y >= image.height)
                    continue;
                for (int col = 0; col < desc.Width; ++col) {
                    int x = desc.Left + col;
                    int index = frame.RasterBits[static_cast<size_t>(row) * desc.Width + col];
                    if (x < 0 || x >= image.width || index == transparent || index >= colors->ColorCount)
                        continue;
                    const GifColorType& c = colors->Colors[index];
                    image.pixels[static_cast<size_t>(y) * image.width + x] = 0xFF000000u | (uint32_t(c.Red) << 16) | (uint32_t(c.Green) << 8) | c.Blue;
                }
            }
            result = std::move(image);
        }
    }
    DGifCloseFile(gif, &error);
    return result;
}

std::optional<Image> decodeWebp(std::string_view bytes)
{
    auto data = reinterpret_cast<const uint8_t*>(bytes.data());
    int width = 0, height = 0;
    if (!WebPGetInfo(data, bytes.size(), &width, &height) || !sizeOk(width, height))
        return std::nullopt;
    Image image { width, height, std::vector<uint32_t>(static_cast<size_t>(width) * height) };
    if (!WebPDecodeBGRAInto(data, bytes.size(), reinterpret_cast<uint8_t*>(image.pixels.data()), image.pixels.size() * 4, width * 4))
        return std::nullopt;
    return image;
}

// For each output index, the input indices and weights that feed it.
struct Tap {
    int index;
    float weight;
};

std::vector<std::vector<Tap>> resampleWeights(int inSize, int outSize)
{
    std::vector<std::vector<Tap>> taps(static_cast<size_t>(outSize));
    float scale = static_cast<float>(inSize) / static_cast<float>(outSize);
    for (int o = 0; o < outSize; ++o) {
        auto& t = taps[static_cast<size_t>(o)];
        if (scale > 1) {
            // Shrinking: average every input pixel the output pixel covers.
            float start = static_cast<float>(o) * scale, end = start + scale;
            for (int i = static_cast<int>(std::floor(start)); i < static_cast<int>(std::ceil(end)) && i < inSize; ++i) {
                float overlap = std::min(end, static_cast<float>(i + 1)) - std::max(start, static_cast<float>(i));
                if (overlap > 0)
                    t.push_back({ i, overlap / scale });
            }
        } else {
            // Growing: blend the two nearest input pixels.
            float center = (static_cast<float>(o) + 0.5f) * scale - 0.5f;
            int i0 = static_cast<int>(std::floor(center));
            float f = center - static_cast<float>(i0);
            t.push_back({ std::clamp(i0, 0, inSize - 1), 1 - f });
            t.push_back({ std::clamp(i0 + 1, 0, inSize - 1), f });
        }
    }
    return taps;
}

} // namespace

std::optional<Image> decodeImage(std::string_view bytes)
{
    if (bytes.starts_with("\x89PNG"))
        return decodePng(bytes);
    if (bytes.starts_with("\xFF\xD8\xFF"))
        return decodeJpeg(bytes);
    if (bytes.starts_with("GIF8"))
        return decodeGif(bytes);
    if (bytes.size() >= 12 && bytes.starts_with("RIFF") && bytes.substr(8, 4) == "WEBP")
        return decodeWebp(bytes);
    return std::nullopt;
}

Image scaleImage(const Image& source, int width, int height)
{
    width = std::max(1, width);
    height = std::max(1, height);
    if (width == source.width && height == source.height)
        return source;

    // Premultiplied float RGBA, resampled horizontally then vertically.
    auto xTaps = resampleWeights(source.width, width);
    auto yTaps = resampleWeights(source.height, height);

    std::vector<float> horizontal(static_cast<size_t>(width) * source.height * 4);
    for (int y = 0; y < source.height; ++y) {
        const uint32_t* row = &source.pixels[static_cast<size_t>(y) * source.width];
        for (int x = 0; x < width; ++x) {
            float acc[4] = {};
            for (const Tap& tap : xTaps[static_cast<size_t>(x)]) {
                uint32_t p = row[tap.index];
                float a = static_cast<float>(p >> 24) / 255;
                acc[0] += static_cast<float>((p >> 16) & 0xFF) * a * tap.weight;
                acc[1] += static_cast<float>((p >> 8) & 0xFF) * a * tap.weight;
                acc[2] += static_cast<float>(p & 0xFF) * a * tap.weight;
                acc[3] += a * tap.weight;
            }
            std::copy(acc, acc + 4, &horizontal[(static_cast<size_t>(y) * width + x) * 4]);
        }
    }

    Image out { width, height, std::vector<uint32_t>(static_cast<size_t>(width) * height) };
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            float acc[4] = {};
            for (const Tap& tap : yTaps[static_cast<size_t>(y)]) {
                const float* p = &horizontal[(static_cast<size_t>(tap.index) * width + x) * 4];
                for (int c = 0; c < 4; ++c)
                    acc[c] += p[c] * tap.weight;
            }
            float a = std::clamp(acc[3], 0.f, 1.f);
            auto channel = [&](float v) { return static_cast<uint32_t>(std::clamp(a > 0 ? v / a : 0.f, 0.f, 255.f) + 0.5f); };
            out.pixels[static_cast<size_t>(y) * width + x] = (static_cast<uint32_t>(a * 255 + 0.5f) << 24)
                | (channel(acc[0]) << 16) | (channel(acc[1]) << 8) | channel(acc[2]);
        }
    }
    return out;
}

} // namespace talon::gfx
