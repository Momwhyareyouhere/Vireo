#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <fontconfig/fontconfig.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include <hb-ft.h>
#include <hb.h>

#include "talon/gfx/Image.h"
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

std::string lowercase(std::string_view s)
{
    std::string out(s);
    for (char& c : out)
        c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    return out;
}

// Code points that belong to the character before them: they must be
// shaped with the same font (emoji sequences, accents, variation selectors).
bool joinsPrevious(uint32_t cp)
{
    return cp == 0x200D || (cp >= 0xFE00 && cp <= 0xFE0F) || (cp >= 0x1F3FB && cp <= 0x1F3FF) || (cp >= 0x0300 && cp <= 0x036F)
        || cp == 0x20E3 || (cp >= 0xE0020 && cp <= 0xE007F);
}

struct Glyph {
    int left = 0, top = 0, width = 0, rows = 0;
    std::vector<uint8_t> mask;              // 8-bit coverage, `width` bytes per row
    std::shared_ptr<const gfx::Image> image; // color glyphs (emoji)
};

// One font file opened at one size.
struct Face {
    FT_Face ft = nullptr;
    hb_font_t* hb = nullptr;
    std::shared_ptr<const std::string> data; // the bytes of a downloaded font
    float scale = 1;                          // bitmap strikes are scaled to the size wanted
    bool color = false;
    float ascent = 0, descent = 0, lineSpacing = 0;
    std::unordered_map<uint32_t, Glyph> glyphs; // by glyph index

    Face() = default;
    Face(const Face&) = delete;
    Face& operator=(const Face&) = delete;
    ~Face()
    {
        if (hb)
            hb_font_destroy(hb);
        if (ft)
            FT_Done_Face(ft);
    }

    // Sets the size; false if the font can't be drawn at all.
    bool setSize(float size)
    {
        color = FT_HAS_COLOR(ft);
        if (FT_IS_SCALABLE(ft)) {
            if (FT_Set_Char_Size(ft, 0, static_cast<FT_F26Dot6>(size * 64), 72, 72) != 0) // 72 dpi: 1pt == 1px
                return false;
        } else if (ft->num_fixed_sizes > 0) {
            // A bitmap font (color emoji): the smallest strike at least as big, scaled down.
            int best = 0;
            for (int i = 0; i < ft->num_fixed_sizes; ++i) {
                float ppem = static_cast<float>(ft->available_sizes[i].y_ppem) / 64;
                float bestPpem = static_cast<float>(ft->available_sizes[best].y_ppem) / 64;
                if ((ppem >= size && (bestPpem < size || ppem < bestPpem)) || (bestPpem < size && ppem > bestPpem))
                    best = i;
            }
            if (FT_Select_Size(ft, best) != 0)
                return false;
            scale = size / (static_cast<float>(ft->available_sizes[best].y_ppem) / 64);
        } else {
            return false;
        }
        const auto& metrics = ft->size->metrics;
        ascent = static_cast<float>(metrics.ascender) / 64 * scale;
        descent = static_cast<float>(-metrics.descender) / 64 * scale;
        lineSpacing = static_cast<float>(metrics.height) / 64 * scale;
        hb = hb_ft_font_create_referenced(ft);
        return true;
    }

    const Glyph& glyph(uint32_t index)
    {
        if (auto it = glyphs.find(index); it != glyphs.end())
            return it->second;
        Glyph g;
        auto flags = static_cast<FT_Int32>(FT_LOAD_DEFAULT | (color ? FT_LOAD_COLOR : 0));
        if (FT_Load_Glyph(ft, index, flags) == 0 && FT_Render_Glyph(ft->glyph, FT_RENDER_MODE_NORMAL) == 0) {
            FT_GlyphSlot slot = ft->glyph;
            const FT_Bitmap& bitmap = slot->bitmap;
            g.left = slot->bitmap_left;
            g.top = slot->bitmap_top;
            g.width = static_cast<int>(bitmap.width);
            g.rows = static_cast<int>(bitmap.rows);
            if (bitmap.pixel_mode == FT_PIXEL_MODE_GRAY) {
                g.mask.resize(static_cast<size_t>(g.width) * g.rows);
                for (int row = 0; row < g.rows; ++row) {
                    const unsigned char* src = bitmap.buffer + static_cast<ptrdiff_t>(row) * bitmap.pitch;
                    std::copy(src, src + g.width, g.mask.begin() + static_cast<ptrdiff_t>(row) * g.width);
                }
            } else if (bitmap.pixel_mode == FT_PIXEL_MODE_BGRA && g.width > 0 && g.rows > 0) {
                // Premultiplied BGRA -> straight 0xAARRGGBB
                gfx::Image image(g.width, g.rows, std::vector<uint32_t>(static_cast<size_t>(g.width) * g.rows));
                for (int row = 0; row < g.rows; ++row) {
                    const unsigned char* src = bitmap.buffer + static_cast<ptrdiff_t>(row) * bitmap.pitch;
                    for (int col = 0; col < g.width; ++col) {
                        uint32_t b = src[col * 4], gr = src[col * 4 + 1], r = src[col * 4 + 2], a = src[col * 4 + 3];
                        if (a > 0 && a < 255) {
                            r = std::min(255u, r * 255 / a);
                            gr = std::min(255u, gr * 255 / a);
                            b = std::min(255u, b * 255 / a);
                        }
                        image.pixels[static_cast<size_t>(row) * g.width + col] = (a << 24) | (r << 16) | (gr << 8) | b;
                    }
                }
                if (scale != 1) {
                    int w = std::max(1, static_cast<int>(std::lround(static_cast<float>(g.width) * scale)));
                    int h = std::max(1, static_cast<int>(std::lround(static_cast<float>(g.rows) * scale)));
                    image = gfx::scaleImage(image, w, h);
                    g.left = static_cast<int>(std::lround(static_cast<float>(g.left) * scale));
                    g.top = static_cast<int>(std::lround(static_cast<float>(g.top) * scale));
                    g.width = w;
                    g.rows = h;
                }
                g.image = std::make_shared<gfx::Image>(std::move(image));
            }
        }
        return glyphs.emplace(index, std::move(g)).first->second;
    }
};

class SystemFontProvider;

struct ShapedGlyph {
    Face* face;
    uint32_t index;
    float x, y;       // offset from the pen start and the baseline
    float advance;
    uint32_t cluster; // byte offset of the character(s) it shows
};

struct Shaped {
    std::vector<ShapedGlyph> glyphs;
    float width = 0;
};

// Text in a primary font, shaped with HarfBuzz; characters it lacks come
// from fallback fonts that have them.
class ShapedFont final : public Font {
public:
    ShapedFont(SystemFontProvider& provider, Face& primary, const FontDescription& description)
        : m_provider(provider), m_primary(primary), m_description(description), m_size(description.size), m_weight(description.weight),
          m_italic(description.italic), m_buffer(hb_buffer_create())
    {
    }

    const Font* withSize(float size) const override;
    ~ShapedFont() override { hb_buffer_destroy(m_buffer); }

    // Layout measures every word: only the width is kept for that.
    float measure(std::string_view text) const override
    {
        if (auto it = m_widths.find(text); it != m_widths.end())
            return it->second;
        if (m_widths.size() > 200'000)
            m_widths.clear();
        float width = shape(text).width;
        m_widths.emplace(std::string(text), width);
        return width;
    }
    float ascent() const override { return m_primary.ascent; }
    float descent() const override { return m_primary.descent; }
    float lineSpacing() const override { return m_primary.lineSpacing; }
    float size() const override { return m_size; }

    size_t offsetAt(std::string_view text, float x) const override
    {
        const Shaped& s = shaped(text);
        for (const ShapedGlyph& g : s.glyphs) {
            if (x < g.x + g.advance / 2)
                return std::min<size_t>(g.cluster, text.size());
        }
        return text.size();
    }

    float xAt(std::string_view text, size_t offset) const override
    {
        if (offset >= text.size())
            return shaped(text).width;
        float x = 0;
        for (const ShapedGlyph& g : shaped(text).glyphs) {
            if (g.cluster < offset)
                x = g.x + g.advance;
        }
        return x;
    }

    void draw(gfx::Canvas& canvas, std::string_view text, float x, float baseline, gfx::Color color,
              float letterSpacing, float wordSpacing) const override
    {
        const Shaped& s = shaped(text);
        float extra = 0;
        for (size_t i = 0; i < s.glyphs.size(); ++i) {
            const ShapedGlyph& sg = s.glyphs[i];
            const Glyph& g = sg.face->glyph(sg.index);
            int gx = static_cast<int>(std::lround(x + sg.x + extra)) + g.left;
            int gy = static_cast<int>(std::lround(baseline - sg.y)) - g.top;
            if (g.image)
                canvas.drawImage(*g.image, gx, gy);
            else if (!g.mask.empty())
                canvas.drawMask(gx, gy, g.mask.data(), g.width, g.rows, g.width, color);
            bool lastOfCluster = i + 1 == s.glyphs.size() || s.glyphs[i + 1].cluster != sg.cluster;
            if (lastOfCluster) {
                extra += letterSpacing;
                if (sg.cluster < text.size() && text[sg.cluster] == ' ')
                    extra += wordSpacing;
            }
        }
    }

private:
    // Glyphs for drawing and carets: kept for recently drawn text only.
    const Shaped& shaped(std::string_view text) const;
    Shaped shape(std::string_view text) const;
    struct TextHash {
        using is_transparent = void;
        size_t operator()(std::string_view s) const { return std::hash<std::string_view> {}(s); }
    };

    SystemFontProvider& m_provider;
    Face& m_primary;
    FontDescription m_description;
    float m_size;
    int m_weight;
    bool m_italic;
    hb_buffer_t* m_buffer;
    mutable std::unordered_map<std::string, Shaped, TextHash, std::equal_to<>> m_cache;
    mutable std::unordered_map<std::string, float, TextHash, std::equal_to<>> m_widths;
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
    std::string lower = lowercase(name);
    if (lower == "system-ui" || lower == "-apple-system" || lower == "blinkmacsystemfont" || lower == "ui-sans-serif")
        return "sans-serif";
    if (lower == "ui-serif")
        return "serif";
    if (lower == "ui-monospace")
        return "monospace";
    return std::string(name);
}

bool isGenericFamily(std::string_view lower)
{
    static constexpr std::string_view generic[] = {
        "serif", "sans-serif", "monospace", "cursive", "fantasy", "system-ui", "ui-sans-serif", "ui-serif",
        "ui-monospace", "ui-rounded", "-apple-system", "blinkmacsystemfont", "math", "emoji",
    };
    return std::find(std::begin(generic), std::end(generic), lower) != std::end(generic);
}

std::vector<std::string> splitFamilies(std::string_view families)
{
    std::vector<std::string> out;
    while (!families.empty()) {
        size_t comma = families.find(',');
        std::string family(trimFamily(families.substr(0, comma)));
        if (!family.empty())
            out.push_back(std::move(family));
        families = comma == std::string_view::npos ? std::string_view {} : families.substr(comma + 1);
    }
    return out;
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
        // Fonts and faces must go before the library.
        m_fonts.clear();
        m_retired.clear();
        m_faces.clear();
        if (m_ready)
            FT_Done_FreeType(m_library);
    }

    const Font& font(const FontDescription& d) override
    {
        std::string key = d.families + "|" + std::to_string(d.weight) + "|" + std::to_string(d.italic) + "|" + std::to_string(d.size);
        if (auto it = m_fonts.find(key); it != m_fonts.end())
            return *it->second;

        std::unique_ptr<Font> font;
        Face* face = nullptr;
        // CSS uses the first family in the list that's available: a web
        // font, a generic family or an installed one.
        auto families = splitFamilies(d.families);
        for (size_t i = 0; i < families.size() && !face; ++i) {
            std::string lower = lowercase(families[i]);
            if (auto web = webFace(lower, d))
                face = web;
            else if (isGenericFamily(lower) || installed(families[i]))
                break; // fontconfig picks from here on
        }
        if (!face)
            face = systemFace(d);
        if (!face) {
            // e.g. a bitmap-only font: retry with the default sans-serif
            FontDescription fallback = d;
            fallback.families = "sans-serif";
            face = systemFace(fallback);
        }
        if (face)
            font = std::make_unique<ShapedFont>(*this, *face, d);
        else
            font = std::make_unique<FallbackFont>(d.size);
        return *m_fonts.emplace(std::move(key), std::move(font)).first->second;
    }

    bool addWebFont(const std::string& family, int minWeight, int maxWeight, bool italic, std::string data) override
    {
        if (!m_ready || data.empty())
            return false;
        auto bytes = std::make_shared<const std::string>(std::move(data));
        FT_Face test = nullptr;
        if (FT_New_Memory_Face(m_library, reinterpret_cast<const FT_Byte*>(bytes->data()), static_cast<FT_Long>(bytes->size()), 0, &test) != 0)
            return false;
        bool scalable = FT_IS_SCALABLE(test);
        FT_Done_Face(test);
        if (!scalable)
            return false;
        m_webFonts.push_back({ lowercase(trimFamily(family)), minWeight, maxWeight, italic, std::move(bytes), m_webFonts.size() });
        // Fonts made before this may now resolve differently; keep the old
        // objects alive (layouts may point at them) but stop handing them out.
        for (auto& [key, f] : m_fonts)
            m_retired.push_back(std::move(f));
        m_fonts.clear();
        return true;
    }

    // A font that has `cp`, for characters the primary font lacks.
    Face* fallback(uint32_t cp, float size, int weight, bool italic, bool preferColor)
    {
        if (!m_ready)
            return nullptr;
        uint64_t key = (static_cast<uint64_t>(cp) << 1) | (preferColor ? 1 : 0);
        if (m_missing.contains(key))
            return nullptr;
        // Fonts already used as fallbacks cover most characters of a script.
        for (const auto& file : m_fallbackFiles) {
            Face* f = fileFace(file, size);
            if (f && (!preferColor || f->color) && FT_Get_Char_Index(f->ft, cp) != 0)
                return f;
        }
        FcPattern* pattern = FcPatternCreate();
        FcPatternAddString(pattern, FC_FAMILY, reinterpret_cast<const FcChar8*>(preferColor ? "emoji" : "sans-serif"));
        FcCharSet* charset = FcCharSetCreate();
        FcCharSetAddChar(charset, cp);
        FcPatternAddCharSet(pattern, FC_CHARSET, charset);
        FcPatternAddInteger(pattern, FC_WEIGHT, FcWeightFromOpenType(weight));
        FcPatternAddInteger(pattern, FC_SLANT, italic ? FC_SLANT_ITALIC : FC_SLANT_ROMAN);
        if (preferColor)
            FcPatternAddBool(pattern, FC_COLOR, FcTrue);
        FcConfigSubstitute(nullptr, pattern, FcMatchPattern);
        FcDefaultSubstitute(pattern);
        FcResult status;
        Face* found = nullptr;
        if (FcFontSet* set = FcFontSort(nullptr, pattern, FcFalse, nullptr, &status)) {
            for (int i = 0; i < set->nfont && !found; ++i) {
                FcCharSet* has = nullptr;
                FcChar8* file = nullptr;
                int index = 0;
                if (FcPatternGetCharSet(set->fonts[i], FC_CHARSET, 0, &has) != FcResultMatch || !FcCharSetHasChar(has, cp))
                    continue;
                if (FcPatternGetString(set->fonts[i], FC_FILE, 0, &file) != FcResultMatch)
                    continue;
                FcPatternGetInteger(set->fonts[i], FC_INDEX, 0, &index);
                std::pair<std::string, int> source { reinterpret_cast<const char*>(file), index };
                Face* f = fileFace(source, size);
                if (f && FT_Get_Char_Index(f->ft, cp) != 0) {
                    found = f;
                    if (std::find(m_fallbackFiles.begin(), m_fallbackFiles.end(), source) == m_fallbackFiles.end())
                        m_fallbackFiles.push_back(source);
                }
            }
            FcFontSetDestroy(set);
        }
        FcCharSetDestroy(charset);
        FcPatternDestroy(pattern);
        if (!found)
            m_missing.insert(key);
        return found;
    }

private:
    struct WebFont {
        std::string family; // lowercase
        int minWeight, maxWeight;
        bool italic;
        std::shared_ptr<const std::string> data;
        size_t id;
    };

    // The best web font of `family` for the weight and style (CSS Fonts 4
    // font matching, simplified: style first, then the closest weight).
    Face* webFace(const std::string& family, const FontDescription& d)
    {
        const WebFont* best = nullptr;
        float bestScore = 0;
        for (const WebFont& w : m_webFonts) {
            if (w.family != family)
                continue;
            float distance = d.weight < w.minWeight ? static_cast<float>(w.minWeight - d.weight)
                : d.weight > w.maxWeight            ? static_cast<float>(d.weight - w.maxWeight)
                                                    : 0;
            float score = distance + (w.italic != d.italic ? 10000 : 0);
            if (!best || score < bestScore) {
                best = &w;
                bestScore = score;
            }
        }
        if (!best)
            return nullptr;
        std::string key = "web:" + std::to_string(best->id) + "|" + std::to_string(d.size);
        if (auto it = m_faces.find(key); it != m_faces.end())
            return it->second.get();
        auto face = std::make_unique<Face>();
        face->data = best->data;
        if (FT_New_Memory_Face(m_library, reinterpret_cast<const FT_Byte*>(best->data->data()), static_cast<FT_Long>(best->data->size()), 0, &face->ft) != 0
            || !face->setSize(d.size))
            return nullptr;
        return m_faces.emplace(std::move(key), std::move(face)).first->second.get();
    }

    bool installed(const std::string& family)
    {
        std::string lower = lowercase(family);
        if (auto it = m_installed.find(lower); it != m_installed.end())
            return it->second;
        FcPattern* pattern = FcPatternCreate();
        FcPatternAddString(pattern, FC_FAMILY, reinterpret_cast<const FcChar8*>(family.c_str()));
        FcObjectSet* objects = FcObjectSetBuild(FC_FAMILY, nullptr);
        FcFontSet* set = FcFontList(nullptr, pattern, objects);
        bool found = set && set->nfont > 0;
        if (set)
            FcFontSetDestroy(set);
        FcObjectSetDestroy(objects);
        FcPatternDestroy(pattern);
        m_installed.emplace(lower, found);
        return found;
    }

    Face* fileFace(const std::pair<std::string, int>& file, float size)
    {
        if (!m_ready || file.first.empty())
            return nullptr;
        std::string key = file.first + "|" + std::to_string(file.second) + "|" + std::to_string(size);
        if (auto it = m_faces.find(key); it != m_faces.end())
            return it->second.get();
        auto face = std::make_unique<Face>();
        if (FT_New_Face(m_library, file.first.c_str(), file.second, &face->ft) != 0 || !face->setSize(size))
            face.reset();
        return m_faces.emplace(std::move(key), std::move(face)).first->second.get();
    }

    // The installed font fontconfig picks for the description. Must be
    // scalable: text fonts shouldn't be bitmap-only.
    Face* systemFace(const FontDescription& d)
    {
        Face* face = fileFace(match(d), d.size);
        return face && FT_IS_SCALABLE(face->ft) ? face : nullptr;
    }

    std::pair<std::string, int> match(const FontDescription& d)
    {
        std::string key = d.families + "|" + std::to_string(d.weight) + "|" + std::to_string(d.italic);
        if (auto it = m_matches.find(key); it != m_matches.end())
            return it->second;

        FcPattern* pattern = FcPatternCreate();
        bool any = false;
        for (const std::string& name : splitFamilies(d.families)) {
            std::string family = mapFamily(name);
            // Emoji fonts in a list are there for emoji glyphs, not for text;
            // fallback finds them when needed.
            if (lowercase(family).find("emoji") != std::string::npos)
                continue;
            FcPatternAddString(pattern, FC_FAMILY, reinterpret_cast<const FcChar8*>(family.c_str()));
            any = true;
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
    std::unordered_map<std::string, std::unique_ptr<Face>> m_faces;
    std::unordered_map<std::string, std::unique_ptr<Font>> m_fonts;
    std::vector<std::unique_ptr<Font>> m_retired;
    std::unordered_map<std::string, std::pair<std::string, int>> m_matches;
    std::unordered_map<std::string, bool> m_installed;
    std::vector<std::pair<std::string, int>> m_fallbackFiles;
    std::unordered_set<uint64_t> m_missing;
    std::vector<WebFont> m_webFonts;
};

const Font* ShapedFont::withSize(float size) const
{
    FontDescription d = m_description;
    d.size = size;
    return &m_provider.font(d);
}

const Shaped& ShapedFont::shaped(std::string_view text) const
{
    if (auto it = m_cache.find(text); it != m_cache.end())
        return it->second;
    // Enough for everything on screen; a page's worth of words isn't kept.
    if (m_cache.size() >= 4096)
        m_cache.clear();
    return m_cache.emplace(std::string(text), shape(text)).first->second;
}

Shaped ShapedFont::shape(std::string_view text) const
{
    // Split the text into runs that one font can show.
    struct Run {
        size_t start, end;
        Face* face;
    };
    std::vector<Run> runs;
    for (size_t i = 0; i < text.size();) {
        size_t start = i;
        uint32_t cp = nextCodePoint(text, i);
        size_t peek = i;
        uint32_t next = i < text.size() ? nextCodePoint(text, peek) : 0;
        Face* face;
        if (joinsPrevious(cp) && !runs.empty())
            face = runs.back().face;
        else if (next == 0xFE0F && !m_primary.color) // emoji presentation asked for
            face = m_provider.fallback(cp, m_size, m_weight, m_italic, true);
        else if (cp < 0x20 || FT_Get_Char_Index(m_primary.ft, cp) != 0)
            face = &m_primary;
        else
            face = m_provider.fallback(cp, m_size, m_weight, m_italic, cp >= 0x1F000);
        if (!face)
            face = cp >= 0x1F000 ? m_provider.fallback(cp, m_size, m_weight, m_italic, false) : nullptr;
        if (!face)
            face = &m_primary; // nobody has it: the primary font's "missing" box
        if (!runs.empty() && runs.back().face == face)
            runs.back().end = i;
        else
            runs.push_back({ start, i, face });
    }

    Shaped result;
    float pen = 0;
    for (const Run& run : runs) {
        hb_buffer_reset(m_buffer);
        hb_buffer_add_utf8(m_buffer, text.data(), static_cast<int>(text.size()), static_cast<unsigned>(run.start), static_cast<int>(run.end - run.start));
        hb_buffer_guess_segment_properties(m_buffer);
        hb_shape(run.face->hb, m_buffer, nullptr, 0);
        unsigned count = 0;
        hb_glyph_info_t* infos = hb_buffer_get_glyph_infos(m_buffer, &count);
        hb_glyph_position_t* positions = hb_buffer_get_glyph_positions(m_buffer, &count);
        float scale = run.face->scale / 64;
        for (unsigned k = 0; k < count; ++k) {
            float advance = static_cast<float>(positions[k].x_advance) * scale;
            result.glyphs.push_back({ run.face, infos[k].codepoint, pen + static_cast<float>(positions[k].x_offset) * scale,
                                      static_cast<float>(positions[k].y_offset) * scale, advance, infos[k].cluster });
            pen += advance;
        }
    }
    result.width = pen;
    return result;
}

} // namespace

size_t Font::offsetAt(std::string_view text, float x) const
{
    size_t previous = 0;
    float previousX = 0;
    for (size_t i = 0; i < text.size();) {
        nextCodePoint(text, i);
        float here = measure(text.substr(0, i));
        if (x < (previousX + here) / 2)
            return previous;
        previous = i;
        previousX = here;
    }
    return text.size();
}

std::unique_ptr<FontProvider> createSystemFontProvider()
{
    return std::make_unique<SystemFontProvider>();
}

} // namespace talon::layout
