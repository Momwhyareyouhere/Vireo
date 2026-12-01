#pragma once

#include <memory>
#include <string>
#include <string_view>

#include "talon/gfx/Canvas.h"

namespace talon::layout {

struct FontDescription {
    std::string families; // the CSS font-family list, e.g. "Georgia, serif"
    float size = 16;      // px
    int weight = 400;     // 100..900
    bool italic = false;
};

class Font {
public:
    virtual ~Font() = default;

    virtual float measure(std::string_view utf8) const = 0; // advance width in px
    virtual float ascent() const = 0;                       // above the baseline, px
    virtual float descent() const = 0;                      // below the baseline, px (positive)
    virtual float lineSpacing() const = 0;                  // "line-height: normal", px
    virtual float size() const = 0;

    // Draws `utf8` with its baseline starting at (x, baseline), adding
    // `letterSpacing` after every character and `wordSpacing` after spaces.
    virtual void draw(gfx::Canvas&, std::string_view /*utf8*/, float /*x*/, float /*baseline*/, gfx::Color,
                      float /*letterSpacing*/ = 0, float /*wordSpacing*/ = 0) const {}

    // The byte offset in `utf8` of the character boundary nearest to `x`
    // px from the start (for placing a caret or selecting text).
    virtual size_t offsetAt(std::string_view utf8, float x) const;
    // The same font at another size (for zoom), or nullptr if it can't be.
    virtual const Font* withSize(float /*size*/) const { return nullptr; }

    // How far from the start the boundary at byte `offset` is, px.
    virtual float xAt(std::string_view utf8, size_t offset) const { return measure(utf8.substr(0, offset)); }
};

// Finds and caches fonts. Layout only talks to this interface, so tests can
// use a fake font with predictable metrics.
class FontProvider {
public:
    virtual ~FontProvider() = default;
    virtual const Font& font(const FontDescription& description) = 0;

    // A downloaded font (@font-face): TrueType, OpenType, WOFF or WOFF2
    // bytes. Later font() calls naming `family` use it for text with a
    // matching weight and style. False if the data isn't a usable font.
    virtual bool addWebFont(const std::string& /*family*/, int /*minWeight*/, int /*maxWeight*/, bool /*italic*/, std::string /*data*/)
    {
        return false;
    }
};

// Installed system fonts, found with fontconfig and measured with FreeType.
std::unique_ptr<FontProvider> createSystemFontProvider();

} // namespace talon::layout
