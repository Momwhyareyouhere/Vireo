#include "talon/gfx/Canvas.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>

#include <zlib.h>

namespace talon::gfx {

namespace {

uint32_t pack(Color c) { return 0xFF000000u | (uint32_t(c.r) << 16) | (uint32_t(c.g) << 8) | c.b; }

float clamp01(float v) { return std::clamp(v, 0.f, 1.f); }

float distanceToSegment(float px, float py, float x0, float y0, float x1, float y1)
{
    float dx = x1 - x0, dy = y1 - y0;
    float lengthSquared = dx * dx + dy * dy;
    float t = lengthSquared > 0 ? clamp01(((px - x0) * dx + (py - y0) * dy) / lengthSquared) : 0;
    float cx = x0 + t * dx - px, cy = y0 + t * dy - py;
    return std::sqrt(cx * cx + cy * cy);
}

} // namespace

void Canvas::resize(int width, int height)
{
    m_width = std::max(0, width);
    m_height = std::max(0, height);
    m_pixels.assign(static_cast<size_t>(m_width) * static_cast<size_t>(m_height), 0xFFFFFFFFu);
    resetClip();
}

Color Canvas::pixel(int x, int y) const
{
    if (x < 0 || y < 0 || x >= m_width || y >= m_height)
        return {};
    uint32_t p = m_pixels[static_cast<size_t>(y) * m_width + x];
    return { uint8_t(p >> 16), uint8_t(p >> 8), uint8_t(p), 255 };
}

void Canvas::setClip(int x, int y, int width, int height)
{
    m_clipX0 = std::clamp(x, 0, m_width);
    m_clipY0 = std::clamp(y, 0, m_height);
    m_clipX1 = std::clamp(x + width, m_clipX0, m_width);
    m_clipY1 = std::clamp(y + height, m_clipY0, m_height);
}

void Canvas::clear(Color color)
{
    uint32_t value = pack(color);
    if (m_alpha)
        value = (uint32_t(color.a) << 24) | (value & 0xFFFFFF);
    std::fill(m_pixels.begin(), m_pixels.end(), value);
}

void Canvas::blend(int x, int y, Color c, unsigned coverage)
{
    unsigned a = c.a * coverage / 255;
    if (a == 0)
        return;
    uint32_t& p = m_pixels[static_cast<size_t>(y) * m_width + x];
    if (a == 255) {
        p = pack(c);
        return;
    }
    unsigned inv = 255 - a;
    if (m_alpha) {
        // "Source over" with a transparent destination.
        unsigned da = p >> 24;
        unsigned outA = a + da * inv / 255;
        if (outA == 0) {
            p = 0;
            return;
        }
        auto mix = [&](unsigned src, unsigned dst) { return (src * a * 255 + dst * da * inv) / (outA * 255); };
        p = (outA << 24) | (mix(c.r, (p >> 16) & 0xFF) << 16) | (mix(c.g, (p >> 8) & 0xFF) << 8) | mix(c.b, p & 0xFF);
        return;
    }
    unsigned r = (c.r * a + ((p >> 16) & 0xFF) * inv) / 255;
    unsigned g = (c.g * a + ((p >> 8) & 0xFF) * inv) / 255;
    unsigned b = (c.b * a + (p & 0xFF) * inv) / 255;
    p = 0xFF000000u | (r << 16) | (g << 8) | b;
}

void Canvas::fillRect(float x, float y, float width, float height, Color color)
{
    if (color.a == 0 || width <= 0 || height <= 0)
        return;
    int x0 = std::max(m_clipX0, static_cast<int>(std::lround(x)));
    int y0 = std::max(m_clipY0, static_cast<int>(std::lround(y)));
    int x1 = std::min(m_clipX1, static_cast<int>(std::lround(x + width)));
    int y1 = std::min(m_clipY1, static_cast<int>(std::lround(y + height)));
    // Keep hairlines visible: a 0.5px border still covers one pixel.
    if (x1 == x0 && width > 0 && x0 < m_clipX1)
        x1 = x0 + 1;
    if (y1 == y0 && height > 0 && y0 < m_clipY1)
        y1 = y0 + 1;

    if (color.a == 255) {
        uint32_t packed = pack(color);
        for (int row = y0; row < y1; ++row)
            std::fill_n(&m_pixels[static_cast<size_t>(row) * m_width + x0], std::max(0, x1 - x0), packed);
        return;
    }
    for (int row = y0; row < y1; ++row) {
        for (int col = x0; col < x1; ++col)
            blend(col, row, color, 255);
    }
}

void Canvas::fillCircle(float cx, float cy, float radius, Color color)
{
    int x0 = std::max(m_clipX0, static_cast<int>(std::floor(cx - radius - 1)));
    int x1 = std::min(m_clipX1, static_cast<int>(std::ceil(cx + radius + 1)));
    int y0 = std::max(m_clipY0, static_cast<int>(std::floor(cy - radius - 1)));
    int y1 = std::min(m_clipY1, static_cast<int>(std::ceil(cy + radius + 1)));
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            float d = std::hypot(static_cast<float>(x) + 0.5f - cx, static_cast<float>(y) + 0.5f - cy);
            blend(x, y, color, static_cast<unsigned>(clamp01(radius - d + 0.5f) * 255));
        }
    }
}

void Canvas::strokeCircle(float cx, float cy, float radius, float thickness, Color color)
{
    float outer = radius + thickness;
    int x0 = std::max(m_clipX0, static_cast<int>(std::floor(cx - outer - 1)));
    int x1 = std::min(m_clipX1, static_cast<int>(std::ceil(cx + outer + 1)));
    int y0 = std::max(m_clipY0, static_cast<int>(std::floor(cy - outer - 1)));
    int y1 = std::min(m_clipY1, static_cast<int>(std::ceil(cy + outer + 1)));
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            float d = std::hypot(static_cast<float>(x) + 0.5f - cx, static_cast<float>(y) + 0.5f - cy);
            blend(x, y, color, static_cast<unsigned>(clamp01(thickness / 2 - std::abs(d - radius) + 0.5f) * 255));
        }
    }
}

void Canvas::drawLine(float x0, float y0, float x1, float y1, float thickness, Color color)
{
    float pad = thickness / 2 + 1;
    int bx0 = std::max(m_clipX0, static_cast<int>(std::floor(std::min(x0, x1) - pad)));
    int bx1 = std::min(m_clipX1, static_cast<int>(std::ceil(std::max(x0, x1) + pad)));
    int by0 = std::max(m_clipY0, static_cast<int>(std::floor(std::min(y0, y1) - pad)));
    int by1 = std::min(m_clipY1, static_cast<int>(std::ceil(std::max(y0, y1) + pad)));
    for (int y = by0; y < by1; ++y) {
        for (int x = bx0; x < bx1; ++x) {
            float d = distanceToSegment(static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f, x0, y0, x1, y1);
            blend(x, y, color, static_cast<unsigned>(clamp01(thickness / 2 - d + 0.5f) * 255));
        }
    }
}

void Canvas::drawMask(int x, int y, const uint8_t* mask, int width, int height, int pitch, Color color)
{
    int startCol = std::max(0, m_clipX0 - x);
    int endCol = std::min(width, m_clipX1 - x);
    int startRow = std::max(0, m_clipY0 - y);
    int endRow = std::min(height, m_clipY1 - y);
    for (int row = startRow; row < endRow; ++row) {
        const uint8_t* line = mask + static_cast<ptrdiff_t>(row) * pitch;
        for (int col = startCol; col < endCol; ++col) {
            if (line[col])
                blend(x + col, y + row, color, line[col]);
        }
    }
}

void Canvas::drawImage(const Image& image, int x, int y)
{
    int startCol = std::max(0, m_clipX0 - x);
    int endCol = std::min(image.width, m_clipX1 - x);
    int startRow = std::max(0, m_clipY0 - y);
    int endRow = std::min(image.height, m_clipY1 - y);
    for (int row = startRow; row < endRow; ++row) {
        const uint32_t* src = &image.pixels[static_cast<size_t>(row) * image.width];
        uint32_t* dst = &m_pixels[static_cast<size_t>(y + row) * m_width + x];
        for (int col = startCol; col < endCol; ++col) {
            uint32_t p = src[col];
            unsigned a = p >> 24;
            if (a == 255)
                dst[col] = p;
            else if (a > 0)
                blend(x + col, y + row, { uint8_t(p >> 16), uint8_t(p >> 8), uint8_t(p), uint8_t(a) }, 255);
        }
    }
}

bool Canvas::writePng(const std::string& path) const
{
    auto appendU32 = [](std::string& out, uint32_t v) {
        for (int shift = 24; shift >= 0; shift -= 8)
            out += static_cast<char>((v >> shift) & 0xFF);
    };
    auto appendChunk = [&](std::string& out, const char* type, const std::string& data) {
        appendU32(out, static_cast<uint32_t>(data.size()));
        std::string body = std::string(type, 4) + data;
        out += body;
        appendU32(out, static_cast<uint32_t>(crc32(0, reinterpret_cast<const Bytef*>(body.data()), static_cast<uInt>(body.size()))));
    };

    // Raw scanlines: a filter byte (0 = none) followed by RGB pixels.
    std::string raw;
    raw.reserve(static_cast<size_t>(m_height) * (1 + static_cast<size_t>(m_width) * 3));
    for (int y = 0; y < m_height; ++y) {
        raw += '\0';
        for (int x = 0; x < m_width; ++x) {
            uint32_t p = m_pixels[static_cast<size_t>(y) * m_width + x];
            raw += static_cast<char>((p >> 16) & 0xFF);
            raw += static_cast<char>((p >> 8) & 0xFF);
            raw += static_cast<char>(p & 0xFF);
        }
    }
    uLongf compressedSize = compressBound(static_cast<uLong>(raw.size()));
    std::string compressed(compressedSize, '\0');
    if (compress2(reinterpret_cast<Bytef*>(compressed.data()), &compressedSize, reinterpret_cast<const Bytef*>(raw.data()),
                  static_cast<uLong>(raw.size()), 6) != Z_OK)
        return false;
    compressed.resize(compressedSize);

    std::string header;
    appendU32(header, static_cast<uint32_t>(m_width));
    appendU32(header, static_cast<uint32_t>(m_height));
    header += std::string("\x08\x02\x00\x00\x00", 5); // 8-bit RGB

    std::string png = "\x89PNG\r\n\x1a\n";
    appendChunk(png, "IHDR", header);
    appendChunk(png, "IDAT", compressed);
    appendChunk(png, "IEND", "");

    std::unique_ptr<FILE, int (*)(FILE*)> file(std::fopen(path.c_str(), "wb"), &std::fclose);
    return file && std::fwrite(png.data(), 1, png.size(), file.get()) == png.size();
}

} // namespace talon::gfx
