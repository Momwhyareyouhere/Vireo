// Tests for the system font engine: shaping, fallback, color emoji.
// These use the fonts installed on the machine, so they only check things
// any reasonable font setup gets right.
#include "Test.h"

#include <cstdio>
#include <fstream>
#include <sstream>

#include "talon/gfx/Canvas.h"
#include "talon/layout/Font.h"

using namespace talon;
using test::expect;
using test::expectEqual;

namespace {

// Pixels drawn, and whether any of them is colored (not gray).
struct Ink {
    int pixels = 0;
    bool colored = false;
};

Ink inkOf(const layout::Font& font, std::string_view text)
{
    gfx::Canvas canvas(400, 60);
    canvas.clear({ 255, 255, 255, 255 });
    font.draw(canvas, text, 5, 40, { 0, 0, 0, 255 });
    Ink ink;
    for (int y = 0; y < 60; ++y) {
        for (int x = 0; x < 400; ++x) {
            auto p = canvas.pixel(x, y);
            if (p.r != 255 || p.g != 255 || p.b != 255)
                ++ink.pixels;
            if (std::abs(p.r - p.g) > 40 || std::abs(p.g - p.b) > 40)
                ink.colored = true;
        }
    }
    return ink;
}

} // namespace

int main()
{
    auto fonts = layout::createSystemFontProvider();
    const layout::Font& font = fonts->font({ "sans-serif", 20, 400, false });

    expect("text has width", font.measure("hello") > 20);
    expectEqual("measure is additive for plain words", font.measure("ab") > font.measure("a"), true);
    expect("text draws", inkOf(font, "hello").pixels > 50);
    expect("plain text isn't colored", !inkOf(font, "hello").colored);

    // Fallback: CJK and emoji aren't in a Latin font, but still draw.
    expect("CJK falls back and draws", inkOf(font, "日本語").pixels > 100);
    expect("emoji draw in color", inkOf(font, "😀").colored);
    float flag = font.measure("🇹🇷"), letters = font.measure("🇹") + font.measure("🇷");
    expect("a flag is one glyph", flag > 0 && flag < letters);
    float family = font.measure("👨‍👩‍👧");
    expect("ZWJ sequence is one emoji", family > 0 && family < font.measure("👨") * 2);

    // Carets
    expectEqual("offset at start", font.offsetAt("hello", 0), size_t { 0 });
    expectEqual("offset at end", font.offsetAt("hello", 1000), size_t { 5 });
    float x2 = font.xAt("hello", 2);
    expect("xAt within the text", x2 > 0 && x2 < font.measure("hello"));
    expectEqual("offsetAt inverts xAt", font.offsetAt("hello", x2 + 1), size_t { 2 });
    expectEqual("offsets land on character boundaries", font.offsetAt("日本語", font.measure("日本語") / 3 + 1), size_t { 3 });

    // Web fonts
    expect("garbage isn't a font", !fonts->addWebFont("Junk", 100, 900, false, "not a font"));
    // Any installed monospace font file, added as a "web font" under a new name.
    std::string path;
    if (FILE* pipe = popen("fc-match -f '%{file}' monospace", "r")) {
        char buffer[512];
        while (size_t n = fread(buffer, 1, sizeof buffer, pipe))
            path.append(buffer, n);
        pclose(pipe);
    }
    std::ifstream file(path, std::ios::binary);
    std::stringstream bytes;
    bytes << file.rdbuf();
    if (!bytes.str().empty()) {
        float before = fonts->font({ "TestWebFont, serif", 20, 400, false }).measure("iiiii");
        expect("a font file is accepted", fonts->addWebFont("TestWebFont", 100, 900, false, bytes.str()));
        float after = fonts->font({ "TestWebFont, serif", 20, 400, false }).measure("iiiii");
        float mono = fonts->font({ "monospace", 20, 400, false }).measure("iiiii");
        expect("the web font is used for its family", before != after && std::abs(after - mono) < 0.5f);
        expect("other families are unaffected", fonts->font({ "serif", 20, 400, false }).measure("iiiii") == before);
        expect("generic family first wins over a later web font",
               fonts->font({ "serif, TestWebFont", 20, 400, false }).measure("iiiii") == before);
    }

    return test::summary("font");
}
