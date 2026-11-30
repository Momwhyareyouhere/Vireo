#include <cstdint>
#include <format>
#include <cmath>
#include <unordered_map>
#include <vector>
#include <utility>

#include <fontconfig/fontconfig.h>
#include <ft2build.h>
#include FT_FREETYPE_H

#include "talon/layout/Font.h"

namespace talon::layout {

namespace {

// Decodes one code point from valid UTF-8 (the engine repairs text on load).
uint32_t nextCodePoint(std::string_view s, size_t& i)
{
    auto byte = [&](size_t k) { return static_cast<uint32_t>(static_cast<unsigned char>(s[k])); };
    uint32_t c = byte(i);
    if (c < 0x80) {
        i += 1;
        return c;
    }
    if (c < 0xE0 && i + 1 < s.size()) {
        uint32_t cp = ((c & 0x1F) << 6) | (byte(i + 1) & 0x3F);
        i += 2;
        return cp;
    }
    if (c < 0xF0 && i + 2 < s.size()) {
        uint32_t cp = ((c & 0x0F) << 12) | ((byte(i + 1) & 0x3F) << 6) | (byte(i + 2) & 0x3F);
        i += 3;
        return cp;
    }
    if (i + 3 < s.size()) {
        uint32_t cp = ((c & 0x07) << 18) | ((byte(i + 1) & 0x3F) << 12) | ((byte(i + 2) & 0x3F) << 6) | (byte(i + 3) & 0x3F);
        i += 4;
        return cp;
    }
    i = s.size();
    return 0xFFFD;
}

class FreeTypeFont final : public Font {
public:
    FreeTypeFont(FT_Face face, float size)
        : m_face(face)
        , m_size(size)
    {
        FT_Set_Char_Size(face, 0, static_cast<FT_F26Dot6>(size * 64), 72, 72); // 72 dpi: 1pt == 1px
        const auto& metrics = face->size->metrics;
        m_ascent = static_cast<float>(metrics.ascender) / 64;
        m_descent = static_cast<float>(-metrics.descender) / 64;
        m_lineSpacing = static_cast<float>(metrics.height) / 64;
    }
    ~FreeTypeFont() override { FT_Done_Face(m_face); }

    float measure(std::string_view text) const override
    {
        float width = 0;
        for (size_t i = 0; i < text.size();) {
            uint32_t cp = nextCodePoint(text, i);
            auto it = m_advances.find(cp);
            if (it == m_advances.end()) {
                float advance = 0;
                FT_UInt glyph = FT_Get_Char_Index(m_face, cp);
                if (FT_Load_Glyph(m_face, glyph, FT_LOAD_DEFAULT) == 0)
                    advance = static_cast<float>(m_face->glyph->advance.x) / 64;
                it = m_advances.emplace(cp, advance).first;
            }
            width += it->second;
        }
        return width;
    }

    float ascent() const override { return m_ascent; }
    float descent() const override { return m_descent; }
    float lineSpacing() const override { return m_lineSpacing; }
    float size() const override { return m_size; }

    void draw(gfx::Canvas& canvas, std::string_view text, float x, float baseline, gfx::Color color,
              float letterSpacing, float wordSpacing) const override
    {
        float pen = x;
        int y = static_cast<int>(std::lround(baseline));
        for (size_t i = 0; i < text.size();) {
            uint32_t cp = nextCodePoint(text, i);
            const Glyph& g = glyph(cp);
            if (!g.bitmap.empty())
                canvas.drawMask(static_cast<int>(std::lround(pen)) + g.left, y - g.top, g.bitmap.data(), g.width, g.rows, g.width, color);
            pen += g.advance + letterSpacing + (cp == ' ' ? wordSpacing : 0);
        }
    }

private:
    struct Glyph {
        float advance = 0;
        int left = 0, top = 0, width = 0, rows = 0;
        std::vector<uint8_t> bitmap; // 8-bit coverage, `width` bytes per row
    };

    const Glyph& glyph(uint32_t cp) const
    {
        if (auto it = m_glyphs.find(cp); it != m_glyphs.end())
            return it->second;
        Glyph g;
        FT_UInt index = FT_Get_Char_Index(m_face, cp);
        if (FT_Load_Glyph(m_face, index, FT_LOAD_DEFAULT) == 0) {
            FT_GlyphSlot slot = m_face->glyph;
            g.advance = static_cast<float>(slot->advance.x) / 64;
            if (FT_Render_Glyph(slot, FT_RENDER_MODE_NORMAL) == 0 && slot->bitmap.pixel_mode == FT_PIXEL_MODE_GRAY) {
                const FT_Bitmap& bitmap = slot->bitmap;
                g.left = slot->bitmap_left;
                g.top = slot->bitmap_top;
                g.width = static_cast<int>(bitmap.width);
                g.rows = static_cast<int>(bitmap.rows);
                g.bitmap.resize(static_cast<size_t>(g.width) * g.rows);
                for (int row = 0; row < g.rows; ++row) {
                    const unsigned char* src = bitmap.buffer + static_cast<ptrdiff_t>(row) * bitmap.pitch;
                    std::copy(src, src + g.width, g.bitmap.begin() + static_cast<ptrdiff_t>(row) * g.width);
                }
            }
        }
        return m_glyphs.emplace(cp, std::move(g)).first->second;
    }

    FT_Face m_face;
    float m_size;
    float m_ascent = 0;
    float m_descent = 0;
    float m_lineSpacing = 0;
    mutable std::unordered_map<uint32_t, float> m_advances;
    mutable std::unordered_map<uint32_t, Glyph> m_glyphs;
};

// Used when no font file can be loaded at all: rough but never crashes.
class FallbackFont final : public Font {
public:
    explicit FallbackFont(float size) : m_size(size) {}
    float measure(std::string_view text) const override
    {
        size_t count = 0;
        for (char c : text)
            count += (static_cast<unsigned char>(c) & 0xC0) != 0x80;
        return static_cast<float>(count) * m_size * 0.5f;
    }
    float ascent() const override { return m_size * 0.8f; }
    float descent() const override { return m_size * 0.2f; }
    float lineSpacing() const override { return m_size * 1.2f; }
    float size() const override { return m_size; }

private:
    float m_size;
};

std::string_view trimFamily(std::string_view name)
{
    while (!name.empty() && (name.front() == ' ' || name.front() == '"' || name.front() == '\''))
        name.remove_prefix(1);
    while (!name.empty() && (name.back() == ' ' || name.back() == '"' || name.back() == '\''))
        name.remove_suffix(1);
    return name;
}

// CSS generic and platform family names that fontconfig doesn't know.
std::string mapFamily(std::string_view name)
{
    std::string lower(name);
    for (char& c : lower)
        c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    if (lower == "system-ui" || lower == "-apple-system" || lower == "blinkmacsystemfont" || lower == "ui-sans-serif")
        return "sans-serif";
    if (lower == "ui-serif")
        return "serif";
    if (lower == "ui-monospace")
        return "monospace";
    return std::string(name);
}

class SystemFontProvider final : public FontProvider {
public:
    SystemFontProvider()
    {
        m_ready = FT_Init_FreeType(&m_library) == 0;
        FcInit();
    }

    ~SystemFontProvider() override
    {
        m_fonts.clear(); // faces must go before the library
        if (m_ready)
            FT_Done_FreeType(m_library);
    }

    const Font& font(const FontDescription& d) override
    {
        std::string key = std::format("{}|{}|{}|{}", d.families, d.weight, d.italic, d.size);
        if (auto it = m_fonts.find(key); it != m_fonts.end())
            return *it->second;

        std::unique_ptr<Font> font;
        FT_Face face = openScalable(match(d));
        if (!face) {
            // e.g. a bitmap-only font: retry with the default sans-serif
            FontDescription fallback = d;
            fallback.families = "sans-serif";
            face = openScalable(match(fallback));
        }
        if (face)
            font = std::make_unique<FreeTypeFont>(face, d.size);
        else
            font = std::make_unique<FallbackFont>(d.size);
        return *m_fonts.emplace(std::move(key), std::move(font)).first->second;
    }

private:
    // Opens a font file, refusing fonts that can't be drawn at any size
    // (bitmap-only fonts such as color emoji).
    FT_Face openScalable(const std::pair<std::string, int>& file)
    {
        FT_Face face = nullptr;
        if (!m_ready || file.first.empty() || FT_New_Face(m_library, file.first.c_str(), file.second, &face) != 0)
            return nullptr;
        if (!FT_IS_SCALABLE(face)) {
            FT_Done_Face(face);
            return nullptr;
        }
        return face;
    }

    std::pair<std::string, int> match(const FontDescription& d)
    {
        std::string key = std::format("{}|{}|{}", d.families, d.weight, d.italic);
        if (auto it = m_matches.find(key); it != m_matches.end())
            return it->second;

        FcPattern* pattern = FcPatternCreate();
        std::string_view families = d.families;
        bool any = false;
        while (!families.empty()) {
            size_t comma = families.find(',');
            std::string family = mapFamily(trimFamily(families.substr(0, comma)));
            std::string lower = family;
            for (char& c : lower)
                c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
            // Emoji fonts in a list are there for emoji glyphs, not for text.
            bool emoji = lower.find("emoji") != std::string::npos;
            if (!family.empty() && !emoji) {
                FcPatternAddString(pattern, FC_FAMILY, reinterpret_cast<const FcChar8*>(family.c_str()));
                any = true;
            }
            families = comma == std::string_view::npos ? std::string_view {} : families.substr(comma + 1);
        }
        if (!any)
            FcPatternAddString(pattern, FC_FAMILY, reinterpret_cast<const FcChar8*>("sans-serif"));
        FcPatternAddInteger(pattern, FC_WEIGHT, FcWeightFromOpenType(d.weight));
        FcPatternAddInteger(pattern, FC_SLANT, d.italic ? FC_SLANT_ITALIC : FC_SLANT_ROMAN);
        FcConfigSubstitute(nullptr, pattern, FcMatchPattern);
        FcDefaultSubstitute(pattern);

        std::pair<std::string, int> result { "", 0 };
        FcResult status;
        if (FcPattern* matched = FcFontMatch(nullptr, pattern, &status)) {
            FcChar8* file = nullptr;
            if (FcPatternGetString(matched, FC_FILE, 0, &file) == FcResultMatch) {
                result.first = reinterpret_cast<const char*>(file);
                FcPatternGetInteger(matched, FC_INDEX, 0, &result.second);
            }
            FcPatternDestroy(matched);
        }
        FcPatternDestroy(pattern);
        m_matches.emplace(std::move(key), result);
        return result;
    }

    FT_Library m_library = nullptr;
    bool m_ready = false;
    std::unordered_map<std::string, std::unique_ptr<Font>> m_fonts;
    std::unordered_map<std::string, std::pair<std::string, int>> m_matches;
};

} // namespace

std::unique_ptr<FontProvider> createSystemFontProvider()
{
    return std::make_unique<SystemFontProvider>();
}

} // namespace talon::layout
