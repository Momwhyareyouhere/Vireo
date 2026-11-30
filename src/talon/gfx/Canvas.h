#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "talon/gfx/Image.h"

namespace talon::gfx {

struct Color {
    uint8_t r = 0, g = 0, b = 0, a = 255;
    bool operator==(const Color&) const = default;
};

// A software-rendered RGB image. Pixels are 0xAARRGGBB (the canvas itself is
// always opaque); drawing blends with anti-aliasing and respects a clip rect.
class Canvas {
public:
    Canvas() = default;
    Canvas(int width, int height) { resize(width, height); }

    void resize(int width, int height);

    // Keep per-pixel alpha (for rendering transparent images such as SVGs).
    void enableAlpha() { m_alpha = true; }
    int width() const { return m_width; }
    int height() const { return m_height; }
    const uint32_t* pixels() const { return m_pixels.data(); }
    Color pixel(int x, int y) const;

    void setClip(int x, int y, int width, int height);
    void resetClip() { setClip(0, 0, m_width, m_height); }
    int clipLeft() const { return m_clipX0; }
    int clipTop() const { return m_clipY0; }
    int clipRight() const { return m_clipX1; }
    int clipBottom() const { return m_clipY1; }

    void clear(Color color);
    void fillRect(float x, float y, float width, float height, Color color);
    void fillCircle(float cx, float cy, float radius, Color color);
    void strokeCircle(float cx, float cy, float radius, float thickness, Color color);
    void drawLine(float x0, float y0, float x1, float y1, float thickness, Color color);

    // Draws an image 1:1 with its top-left at (x, y), blending its alpha.
    void drawImage(const Image& image, int x, int y);

    // Draws an 8-bit coverage mask (e.g. a glyph) in `color`.
    void drawMask(int x, int y, const uint8_t* mask, int width, int height, int pitch, Color color);

    bool writePng(const std::string& path) const;

private:
    void blend(int x, int y, Color color, unsigned coverage);

    int m_width = 0;
    int m_height = 0;
    std::vector<uint32_t> m_pixels;
    bool m_alpha = false;
    int m_clipX0 = 0, m_clipY0 = 0, m_clipX1 = 0, m_clipY1 = 0;
};

} // namespace talon::gfx
