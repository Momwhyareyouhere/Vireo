#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

#include "Test.h"
#include "talon/Page.h"
#include "talon/css/Stylesheet.h"
#include "talon/gfx/Canvas.h"
#include "talon/gfx/Image.h"
#include "talon/html/Parser.h"
#include "talon/net/Loader.h"

using namespace talon;
using test::expect;
using test::expectEqual;

namespace {

// A 1x1 red GIF.
const std::string kRedGif("GIF89a\x01\x00\x01\x00\x80\x00\x00\xff\x00\x00\x00\x00\x00,\x00\x00\x00\x00\x01\x00\x01\x00\x00\x02\x02" "D\x01\x00;", 35);
const char* kRedGifDataUrl = "data:image/gif;base64,R0lGODlhAQABAIAAAP8AAAAAACwAAAAAAQABAAACAkQBADs=";

std::string hex(uint32_t pixel)
{
    char buffer[16];
    std::snprintf(buffer, sizeof buffer, "%08X", pixel);
    return buffer;
}

std::string pixelAt(const gfx::Canvas& canvas, int x, int y)
{
    auto c = canvas.pixel(x, y);
    char buffer[16];
    std::snprintf(buffer, sizeof buffer, "%d,%d,%d", c.r, c.g, c.b);
    return buffer;
}

class FixedFont final : public layout::Font {
public:
    explicit FixedFont(float size) : m_size(size) {}
    float measure(std::string_view text) const override { return static_cast<float>(text.size()) * m_size / 2; }
    float ascent() const override { return m_size * 0.8f; }
    float descent() const override { return m_size * 0.2f; }
    float lineSpacing() const override { return m_size * 1.25f; }
    float size() const override { return m_size; }

private:
    float m_size;
};

class FixedFonts final : public layout::FontProvider {
public:
    const layout::Font& font(const layout::FontDescription& d) override
    {
        auto& slot = m_fonts[d.size];
        if (!slot)
            slot = std::make_unique<FixedFont>(d.size);
        return *slot;
    }

private:
    std::map<float, std::unique_ptr<FixedFont>> m_fonts;
};

// Every <img> and every background is the same 200x100 image.
class FakeImages final : public layout::ImageSource {
public:
    FakeImages()
    {
        auto image = std::make_shared<gfx::Image>();
        image->width = 200;
        image->height = 100;
        image->pixels.assign(200 * 100, 0xFF00FF00u);
        m_image = image;
    }
    std::shared_ptr<const gfx::Image> image(const dom::Element&) const override { return m_image; }
    std::shared_ptr<const gfx::Image> backgroundImage(std::string_view v) const override
    {
        return v.starts_with("url(") ? m_image : nullptr;
    }

private:
    std::shared_ptr<const gfx::Image> m_image;
};

std::string imageBox(std::string_view html, std::string_view css)
{
    FixedFonts fonts;
    FakeImages images;
    auto document = html::Parser(html).parse();
    css::StyleResolver resolver;
    resolver.addStylesheet(css::parseStylesheet(css));
    auto styled = resolver.resolve(*document);
    auto root = layout::layoutDocument(*styled, { 800, 600 }, fonts, &images);

    auto find = [](auto& self, const layout::LayoutBox& box) -> const layout::LayoutBox* {
        if (box.element() && box.element()->tagName() == "img")
            return &box;
        for (const auto& child : box.children)
            if (auto f = self(self, *child))
                return f;
        for (const auto& line : box.lines)
            for (const auto& f : line.fragments)
                if (f.box)
                    if (auto found = self(self, *f.box))
                        return found;
        return nullptr;
    };
    auto img = find(find, *root);
    if (!img)
        return "<missing>";
    return std::to_string(static_cast<int>(img->content.width)) + "x" + std::to_string(static_cast<int>(img->content.height));
}

} // namespace

int main()
{
    // --- Decoding ---
    {
        gfx::Canvas canvas(4, 3);
        canvas.clear({ 10, 20, 30, 255 });
        canvas.fillRect(1, 1, 1, 1, { 200, 100, 50, 255 });
        std::string path = "image_test_roundtrip.png";
        canvas.writePng(path);
        std::ifstream file(path, std::ios::binary);
        std::stringstream bytes;
        bytes << file.rdbuf();
        std::remove(path.c_str());

        auto png = gfx::decodeImage(bytes.str());
        expect("png decodes", png.has_value());
        if (png) {
            expectEqual("png size", std::to_string(png->width) + "x" + std::to_string(png->height), "4x3");
            expectEqual("png pixel", hex(png->pixels[1 * 4 + 1]), "FFC86432");
            expectEqual("png background", hex(png->pixels[0]), "FF0A141E");
        }
        expect("truncated png fails", !gfx::decodeImage(bytes.str().substr(0, 40)));
    }
    {
        auto gif = gfx::decodeImage(kRedGif);
        expect("gif decodes", gif.has_value());
        if (gif)
            expectEqual("gif pixel", hex(gif->pixels[0]), "FFFF0000");
    }
    expect("garbage fails", !gfx::decodeImage("definitely not an image"));
    expect("empty fails", !gfx::decodeImage(""));
    expect("fake jpeg header fails", !gfx::decodeImage(std::string("\xFF\xD8\xFF\xE0garbage", 11)));

    // --- Scaling ---
    {
        gfx::Image checker { 2, 2, { 0xFF000000u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFF000000u } };
        auto small = gfx::scaleImage(checker, 1, 1);
        expectEqual("shrinking averages", hex(small.pixels[0]), "FF808080");
        gfx::Image red { 1, 1, { 0xFFFF0000u } };
        auto big = gfx::scaleImage(red, 3, 3);
        expectEqual("growing keeps color", hex(big.pixels[4]), "FFFF0000");
        gfx::Image edge { 2, 1, { 0xFFFF0000u, 0x00000000u } };
        expectEqual("premultiplied: no dark fringe", hex(gfx::scaleImage(edge, 1, 1).pixels[0]), "80FF0000");
    }

    // --- data: URLs ---
    {
        auto text = net::load(*net::URL::parse("data:text/plain;base64,SGVsbG8="));
        expectEqual("base64 data URL", text ? text->body : text.error(), "Hello");
        auto plain = net::load(*net::URL::parse("data:,a%20b"));
        expectEqual("percent data URL", plain ? plain->body : plain.error(), "a b");
        expectEqual("default mime", plain ? plain->mimeType() : "", "text/plain");
        auto gif = net::load(*net::URL::parse(kRedGifDataUrl));
        expect("gif data URL", gif && gif->body == kRedGif && gif->mimeType() == "image/gif");
        expect("bad base64", !net::load(*net::URL::parse("data:;base64,@@@")));
    }
    {
        std::vector<net::URL> urls { *net::URL::parse("data:,one"), *net::URL::parse("data:,two"), *net::URL::parse("data:,three") };
        auto results = net::loadAll(urls);
        expect("loadAll keeps order", results.size() == 3 && results[0] && results[0]->body == "one" && results[2] && results[2]->body == "three");
    }

    // --- CSS url() ---
    expectEqual("cssUrl quoted", css::cssUrl(" url('a b.png') ").value_or("?"), "a b.png");
    expectEqual("cssUrl bare", css::cssUrl("url(x.png)").value_or("?"), "x.png");
    expect("cssUrl rejects others", !css::cssUrl("none"));
    {
        auto sheet = css::parseStylesheet("a { background: url(img/x.png) no-repeat, url(\"y.png\") }");
        css::rewriteUrls(sheet, [](std::string_view u) { return "https://cdn/" + std::string(u); });
        expectEqual("rewriteUrls", sheet.rules[0].declarations[0].value, "url(\"https://cdn/img/x.png\") no-repeat, url(\"https://cdn/y.png\")");
    }
    {
        auto document = html::Parser("<p id=p>x</p>").parse();
        css::StyleResolver resolver;
        resolver.addStylesheet(css::parseStylesheet("p { background: #fff url(a.png) no-repeat center / cover }"));
        auto styled = resolver.resolve(*document);
        // html > body > p
        const auto& p = *styled->children.back()->children.front();
        expectEqual("shorthand image", *p.style.get("background-image"), "url(a.png)");
        expectEqual("shorthand color", *p.style.get("background-color"), "#fff");
        expectEqual("shorthand repeat", *p.style.get("background-repeat"), "no-repeat");
        expectEqual("shorthand position", *p.style.get("background-position"), "center");
        expectEqual("shorthand size", *p.style.get("background-size"), "cover");
    }

    // --- Layout: natural size and aspect ratio (fake image is 200x100) ---
    expectEqual("natural size", imageBox("<img>", ""), "200x100");
    expectEqual("width keeps ratio", imageBox("<img>", "img{width:50px}"), "50x25");
    expectEqual("height keeps ratio", imageBox("<img>", "img{height:50px}"), "100x50");
    expectEqual("attributes", imageBox("<img width=30 height=60>", ""), "30x60");
    expectEqual("css width + height:auto beats attribute", imageBox("<img width=10 height=10>", "img{width:40px;height:auto}"), "40x20");
    expectEqual("max-width scales height", imageBox("<div style='width:80px'><img></div>", "img{max-width:100%}"), "80x40");
    expectEqual("both css sizes", imageBox("<img>", "img{width:10px;height:70px}"), "10x70");

    // --- Painting ---
    {
        FixedFonts fonts;
        FakeImages images;
        auto document = html::Parser("<div id=d></div>").parse();
        css::StyleResolver resolver;
        resolver.addStylesheet(css::parseStylesheet("body{margin:0} div{width:300px;height:50px;background:url(g.png) no-repeat 0 0 / 20px 10px}"));
        auto styled = resolver.resolve(*document);
        auto root = layout::layoutDocument(*styled, { 400, 100 }, fonts, &images);
        auto list = paint::buildDisplayList(*root, fonts, &images);
        gfx::Canvas canvas(400, 100);
        canvas.clear(list.background);
        paint::rasterize(list, canvas, 0, 0);
        expectEqual("background image drawn", pixelAt(canvas, 5, 5), "0,255,0");
        expectEqual("no-repeat stops", pixelAt(canvas, 25, 5), "255,255,255");
        expectEqual("not below the tile", pixelAt(canvas, 5, 15), "255,255,255");
    }
    {
        FixedFonts fonts;
        FakeImages images;
        auto document = html::Parser("<div></div>").parse();
        css::StyleResolver resolver;
        resolver.addStylesheet(css::parseStylesheet("body{margin:0} div{width:100px;height:30px;background-image:url(g.png);background-size:20px 10px;background-repeat:repeat-x}"));
        auto styled = resolver.resolve(*document);
        auto root = layout::layoutDocument(*styled, { 400, 100 }, fonts, &images);
        auto list = paint::buildDisplayList(*root, fonts, &images);
        gfx::Canvas canvas(400, 100);
        canvas.clear(list.background);
        paint::rasterize(list, canvas, 0, 0);
        expectEqual("repeat-x tiles across", pixelAt(canvas, 95, 5), "0,255,0");
        expectEqual("clipped to the box", pixelAt(canvas, 105, 5), "255,255,255");
        expectEqual("repeat-x not down", pixelAt(canvas, 50, 20), "255,255,255");
    }

    // --- End to end: a page with a data: image ---
    {
        FixedFonts fonts;
        net::Response response;
        response.url = *net::URL::parse("https://test.example/");
        response.status = 200;
        response.headers.add("Content-Type", "text/html");
        response.body = std::string("<body style='margin:0'><img src='") + kRedGifDataUrl + "' style='width:40px;height:40px'>";
        auto page = Page::fromResponse(std::move(response), fonts, { 100, 100 }, Page::Subresources::All);
        expectEqual("image loaded", page->timings().imageCount, 1u);
        gfx::Canvas canvas(100, 100);
        canvas.clear(page->displayList().background);
        paint::rasterize(page->displayList(), canvas, 0, 0);
        expectEqual("image painted, scaled up", pixelAt(canvas, 20, 20), "255,0,0");
    }

    return test::summary("image");
}
