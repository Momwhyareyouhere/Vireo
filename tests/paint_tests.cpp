#include <cstdio>
#include <fstream>
#include <string>

#include "Test.h"
#include "talon/Page.h"
#include "talon/gfx/Canvas.h"
#include "talon/paint/Color.h"

using namespace talon;
using test::expect;
using test::expectEqual;

namespace {

std::string colorString(std::optional<gfx::Color> c)
{
    if (!c)
        return "<invalid>";
    char buffer[32];
    std::snprintf(buffer, sizeof buffer, "%d,%d,%d,%d", c->r, c->g, c->b, c->a);
    return buffer;
}

std::string color(std::string_view css) { return colorString(paint::parseColor(css, { 1, 2, 3, 255 })); }

// A fake font: every character is a solid block, half the font size wide.
class BlockFonts;

class BlockFont final : public layout::Font {
public:
    BlockFont(float size, BlockFonts& fonts) : m_size(size), m_fonts(fonts) {}
    const layout::Font* withSize(float size) const override;
    float measure(std::string_view text) const override { return static_cast<float>(text.size()) * m_size / 2; }
    float ascent() const override { return m_size * 0.8f; }
    float descent() const override { return m_size * 0.2f; }
    float lineSpacing() const override { return m_size * 1.25f; }
    float size() const override { return m_size; }
    void draw(gfx::Canvas& canvas, std::string_view text, float x, float baseline, gfx::Color c, float, float) const override
    {
        canvas.fillRect(x, baseline - ascent(), measure(text), ascent(), c);
    }

private:
    float m_size;
    BlockFonts& m_fonts;
};

class BlockFonts final : public layout::FontProvider {
public:
    const layout::Font& font(const layout::FontDescription& d) override
    {
        auto& slot = m_fonts[d.size];
        if (!slot)
            slot = std::make_unique<BlockFont>(d.size, *this);
        return *slot;
    }

private:
    std::map<float, std::unique_ptr<BlockFont>> m_fonts;
};

const layout::Font* BlockFont::withSize(float size) const { return &m_fonts.font({ "", size, 400, false }); }

std::unique_ptr<Page> pageFrom(const std::string& html, layout::FontProvider& fonts, const std::string& url = "https://test.example/dir/page.html")
{
    net::Response response;
    response.url = *net::URL::parse(url);
    response.status = 200;
    response.headers.add("Content-Type", "text/html");
    response.body = html;
    return Page::fromResponse(std::move(response), fonts, { 200, 100 }, Page::Subresources::None);
}

gfx::Canvas render(const Page& page)
{
    gfx::Canvas canvas(200, 100);
    canvas.clear(page.displayList().background);
    paint::rasterize(page.displayList(), canvas, 0, 0);
    return canvas;
}

} // namespace

int main()
{
    // --- Colors ---
    expectEqual("named", color("red"), "255,0,0,255");
    expectEqual("named, any case", color("CornflowerBlue"), "100,149,237,255");
    expectEqual("#rgb", color("#f80"), "255,136,0,255");
    expectEqual("#rgba", color("#f808"), "255,136,0,136");
    expectEqual("#rrggbb", color("#336699"), "51,102,153,255");
    expectEqual("#rrggbbaa", color("#33669980"), "51,102,153,128");
    expectEqual("rgb()", color("rgb(10, 20, 30)"), "10,20,30,255");
    expectEqual("rgba()", color("rgba(10,20,30,0.5)"), "10,20,30,128");
    expectEqual("rgb() space syntax", color("rgb(10 20 30 / 50%)"), "10,20,30,128");
    expectEqual("rgb() percentages", color("rgb(100%, 0%, 50%)"), "255,0,128,255");
    expectEqual("hsl()", color("hsl(120, 100%, 50%)"), "0,255,0,255");
    expectEqual("hsl() gray", color("hsl(0, 0%, 50%)"), "128,128,128,255");
    expectEqual("transparent", color("transparent"), "0,0,0,0");
    expectEqual("currentcolor", color("currentColor"), "1,2,3,255");
    expectEqual("light-dark()", color("light-dark(#eee, #222)"), "238,238,238,255");
    expectEqual("bad hex", color("#12"), "<invalid>");
    expectEqual("unknown name", color("notacolor"), "<invalid>");

    // --- Canvas ---
    {
        gfx::Canvas canvas(10, 10);
        canvas.clear({ 255, 255, 255, 255 });
        canvas.fillRect(2, 2, 3, 3, { 255, 0, 0, 255 });
        expectEqual("filled pixel", colorString(canvas.pixel(3, 3)), "255,0,0,255");
        expectEqual("outside fill", colorString(canvas.pixel(6, 6)), "255,255,255,255");
        canvas.fillRect(0, 0, 10, 10, { 0, 0, 0, 128 });
        expectEqual("alpha blend", colorString(canvas.pixel(8, 8)), "127,127,127,255");
        canvas.setClip(0, 0, 5, 5);
        canvas.fillRect(0, 0, 10, 10, { 0, 0, 255, 255 });
        expectEqual("inside clip", colorString(canvas.pixel(4, 4)), "0,0,255,255");
        expectEqual("clipped out", colorString(canvas.pixel(5, 5)), "127,127,127,255");
        canvas.resetClip();
        canvas.fillCircle(5, 5, 3, { 0, 255, 0, 255 });
        expectEqual("circle center", colorString(canvas.pixel(5, 5)), "0,255,0,255");

        std::string path = "paint_test_output.png";
        expect("writes png", canvas.writePng(path));
        std::ifstream png(path, std::ios::binary);
        std::string header(8, '\0');
        png.read(header.data(), 8);
        expectEqual("png signature", header, std::string("\x89PNG\r\n\x1a\n", 8));
        std::remove(path.c_str());
    }

    // --- Display list and rendering ---
    BlockFonts fonts;
    {
        auto page = pageFrom("<body style='margin:0;background:#00f'><div style='margin:10px;width:50px;height:20px;background:red;border:2px solid lime'></div>", fonts);
        const auto& list = page->displayList();
        expectEqual("body background covers canvas", colorString(list.background), "0,0,255,255");
        gfx::Canvas canvas = render(*page);
        expectEqual("canvas background", colorString(canvas.pixel(150, 80)), "0,0,255,255");
        expectEqual("box background", colorString(canvas.pixel(30, 20)), "255,0,0,255");
        expectEqual("box border", colorString(canvas.pixel(10, 20)), "0,255,0,255");
    }
    {
        auto page = pageFrom("<body style='margin:0'><p style='margin:0;color:#123456'>Hi</p>", fonts);
        gfx::Canvas canvas = render(*page);
        // 16px font: "Hi" is 16px wide; the block font fills ascent (12.8px) above the baseline (14.8).
        expectEqual("text drawn in its color", colorString(canvas.pixel(4, 8)), "18,52,86,255");
        expectEqual("no text past its width", colorString(canvas.pixel(20, 8)), "255,255,255,255");
    }
    {
        auto page = pageFrom("<body style='margin:0'><a href=x style='color:#000'>link</a>", fonts);
        bool underlined = false;
        for (const auto& item : page->displayList().items)
            underlined = underlined || (item.kind == paint::DisplayItem::Kind::Rect && item.height <= 2 && item.width == 32);
        expect("links are underlined", underlined);
    }
    {
        auto page = pageFrom("<ul><li>a<li>b</ul><ol start=3><li>x<li>y</ol>", fonts);
        int discs = 0;
        std::string numbers;
        for (const auto& item : page->displayList().items) {
            if (item.kind == paint::DisplayItem::Kind::Disc)
                ++discs;
            if (item.kind == paint::DisplayItem::Kind::Text && item.text.ends_with("."))
                numbers += item.text;
        }
        expectEqual("bullets", discs, 2);
        expectEqual("ol numbers with start", numbers, "3.4.");
    }
    {
        auto page = pageFrom("<p style='visibility:hidden'>secret</p>", fonts);
        bool anyText = false;
        for (const auto& item : page->displayList().items)
            anyText = anyText || item.kind == paint::DisplayItem::Kind::Text;
        expect("visibility hidden paints nothing", !anyText);
    }

    {
        auto page = pageFrom("<div style='opacity:0;background:red'>gone</div><ul style='list-style:none'><li>x</ul>", fonts);
        expectEqual("opacity 0 and list-style none paint nothing", page->displayList().items.size(), 1u); // just "x"
        auto half = pageFrom("<div style='opacity:0.5;background:#f00;height:10px'></div>", fonts);
        bool faded = false;
        for (const auto& item : half->displayList().items)
            faded = faded || (item.kind == paint::DisplayItem::Kind::Rect && item.color.a == 128);
        expect("opacity 0.5 halves alpha", faded);
    }

    // --- Positioning, z-index, clipping, fixed ---
    {
        auto page = pageFrom("<body style='margin:0'><div style='position:relative;height:20px;background:red'></div>"
                             "<div style='margin-top:-20px;height:20px;background:blue'></div>", fonts);
        expectEqual("positioned paints above later content", colorString(render(*page).pixel(5, 5)), "255,0,0,255");
    }
    {
        auto page = pageFrom("<body style='margin:0'><div style='position:relative;z-index:2;height:20px;background:red'></div>"
                             "<div style='position:relative;z-index:1;margin-top:-20px;height:20px;background:blue'></div>", fonts);
        expectEqual("higher z-index wins", colorString(render(*page).pixel(5, 5)), "255,0,0,255");
    }
    {
        auto page = pageFrom("<body style='margin:0'><div style='overflow:hidden;width:10px;height:10px'>"
                             "<div style='width:100px;height:100px;background:red'></div></div>", fonts);
        gfx::Canvas canvas = render(*page);
        expectEqual("inside the clip", colorString(canvas.pixel(5, 5)), "255,0,0,255");
        expectEqual("outside the clip", colorString(canvas.pixel(50, 5)), "255,255,255,255");
        expectEqual("below the clip", colorString(canvas.pixel(5, 50)), "255,255,255,255");
    }
    {
        // The classic "visually hidden" pattern used for screen-reader text.
        auto page = pageFrom("<body style='margin:0'><a href=#main style='position:absolute;width:1px;height:1px;overflow:hidden'>Skip to content</a>", fonts);
        gfx::Canvas canvas = render(*page);
        expectEqual("screen-reader text stays hidden", colorString(canvas.pixel(20, 8)), "255,255,255,255");
    }
    {
        auto page = pageFrom("<body style='margin:0'><div style='height:1000px'></div>"
                             "<div style='position:fixed;top:0;left:0;width:20px;height:20px;background:lime'>"
                             "<a href='/top' style='display:block;height:20px'></a></div>", fonts);
        gfx::Canvas canvas(200, 100);
        canvas.clear(page->displayList().background);
        paint::rasterize(page->displayList(), canvas, 0, -500, 0); // scrolled 500px down
        expectEqual("fixed box stays on screen", colorString(canvas.pixel(5, 5)), "0,255,0,255");
        auto link = page->linkAt(5, 505, 500);
        expectEqual("fixed link clickable while scrolled", link ? link->serialize() : "<none>", "https://test.example/top");
    }

    {
        auto quirks = pageFrom("<center><table><tr><td>x</td></tr></table></center>", fonts);
        auto standards = pageFrom("<!DOCTYPE html><p>x", fonts);
        expect("no doctype: quirks mode", quirks->quirksMode());
        expect("doctype: standards mode", !standards->quirksMode());
    }

    {
        auto page = pageFrom("<style>a::before{content:'>> '}</style><body style='margin:0'><a href='/gen'>go</a>", fonts);
        auto link = page->linkAt(4, 8); // on the generated ">> "
        expectEqual("generated content is part of its link", link ? link->serialize() : "<none>", "https://test.example/gen");
        expect("generated text is painted", [&] {
            for (const auto& item : page->displayList().items)
                if (item.kind == paint::DisplayItem::Kind::Text && item.text.starts_with(">>"))
                    return true;
            return false;
        }());
    }

    // --- Rounded corners, shadows, gradients ---
    {
        auto page = pageFrom("<body style='margin:0'><div style='margin:10px;width:100px;height:60px;background:#f00;border-radius:20px'></div>", fonts);
        gfx::Canvas canvas = render(*page);
        expectEqual("rounded: middle is filled", colorString(canvas.pixel(60, 40)), "255,0,0,255");
        expectEqual("rounded: corner is cut", colorString(canvas.pixel(11, 11)), "255,255,255,255");
        expectEqual("rounded: edge middle is filled", colorString(canvas.pixel(60, 11)), "255,0,0,255");
    }
    {
        auto page = pageFrom("<body style='margin:0'><div style='width:80px;height:80px;background:#00f;border-radius:50%'></div>", fonts);
        gfx::Canvas canvas = render(*page);
        expectEqual("50% makes a circle: center", colorString(canvas.pixel(40, 40)), "0,0,255,255");
        expectEqual("50% makes a circle: corner empty", colorString(canvas.pixel(5, 5)), "255,255,255,255");
        expectEqual("50% makes a circle: edge filled", colorString(canvas.pixel(40, 2)), "0,0,255,255");
    }
    {
        auto page = pageFrom("<body style='margin:0'><div style='margin:5px;width:60px;height:60px;border:6px solid #0f0;border-radius:16px'></div>", fonts);
        gfx::Canvas canvas = render(*page);
        expectEqual("rounded border: on the ring", colorString(canvas.pixel(40, 7)), "0,255,0,255");
        expectEqual("rounded border: inside is empty", colorString(canvas.pixel(40, 40)), "255,255,255,255");
        expectEqual("rounded border: outer corner cut", colorString(canvas.pixel(6, 6)), "255,255,255,255");
    }
    {
        auto page = pageFrom("<body style='margin:0'><div style='margin:30px;width:40px;height:40px;background:#fff;box-shadow:10px 10px 0 #000'></div>", fonts);
        gfx::Canvas canvas = render(*page);
        expectEqual("hard shadow, offset", colorString(canvas.pixel(75, 75)), "0,0,0,255");
        expectEqual("shadow under the box", colorString(canvas.pixel(50, 50)), "255,255,255,255");
        expectEqual("no shadow outside", colorString(canvas.pixel(25, 75)), "255,255,255,255");
        auto blurred = pageFrom("<body style='margin:0'><div style='margin:30px;width:40px;height:40px;box-shadow:0 0 20px #000'></div>", fonts);
        gfx::Canvas soft = render(*blurred);
        auto edge = soft.pixel(28, 50), far = soft.pixel(15, 50);
        expect("blur fades out", edge.r < far.r && far.r < 255);
    }
    {
        auto page = pageFrom("<body style='margin:0'><div style='width:100px;height:20px;background:linear-gradient(to right, #000, #fff)'></div>", fonts);
        gfx::Canvas canvas = render(*page);
        auto left = canvas.pixel(2, 10), middle = canvas.pixel(50, 10), right = canvas.pixel(97, 10);
        expect("linear gradient goes dark to light", left.r < 15 && right.r > 240);
        expect("linear gradient middle is gray", middle.r > 110 && middle.r < 145);
        auto vertical = render(*pageFrom("<body style='margin:0'><div style='width:20px;height:100px;background:linear-gradient(#f00, #00f)'></div>", fonts));
        expect("default direction is to bottom", vertical.pixel(10, 2).r > 240 && vertical.pixel(10, 97).b > 240);
        auto stops = render(*pageFrom("<body style='margin:0'><div style='width:100px;height:10px;background:linear-gradient(90deg, red 50%, blue 50%)'></div>", fonts));
        expect("hard stops", stops.pixel(40, 5).r == 255 && stops.pixel(60, 5).b == 255);
        auto radial = render(*pageFrom("<body style='margin:0'><div style='width:100px;height:100px;background:radial-gradient(circle, #fff 0, #000 50px)'></div>", fonts));
        expect("radial: light center, dark edge", radial.pixel(50, 50).r > 240 && radial.pixel(98, 50).r < 15);
        auto rounded = render(*pageFrom("<body style='margin:0'><div style='width:60px;height:60px;border-radius:50%;background:linear-gradient(#f00,#f00)'></div>", fonts));
        expectEqual("gradients get rounded corners", colorString(rounded.pixel(3, 3)), "255,255,255,255");
        expectEqual("rounded gradient center", colorString(rounded.pixel(30, 30)), "255,0,0,255");
    }

    // --- text-overflow, sticky ---
    {
        auto page = pageFrom("<body style='margin:0'><div style='width:50px;white-space:nowrap;overflow:hidden;text-overflow:ellipsis'>abcdefghijkl</div>", fonts);
        std::string shown;
        for (const auto& item : page->displayList().items)
            if (item.kind == paint::DisplayItem::Kind::Text)
                shown = item.text;
        // The test font is 8px per byte, so "…" (3 bytes of UTF-8) is 24px:
        // 50px leaves room for 3 letters before it.
        expectEqual("ellipsis", shown, "abc\xE2\x80\xA6");
    }
    {
        auto page = pageFrom("<body style='margin:0'><div style='height:300px'>"
                             "<div style='position:sticky;top:0;height:20px;background:#f00'></div><div style='height:200px'></div></div>"
                             "<div style='height:1000px'></div>", fonts);
        auto at = [&](float scroll, int y) {
            gfx::Canvas canvas(200, 100);
            canvas.clear(page->displayList().background);
            paint::rasterize(page->displayList(), canvas, 0, -scroll, 0);
            return colorString(canvas.pixel(10, y));
        };
        expectEqual("sticky before scrolling", at(0, 10), "255,0,0,255");
        expectEqual("sticky stays at the top", at(150, 10), "255,0,0,255");
        expectEqual("sticky leaves with its container", at(290, 10), "255,255,255,255");
        expectEqual("sticky at the container's end", at(270, 5), "255,0,0,255");
    }

    // --- :hover ---
    {
        auto page = pageFrom("<style>a:hover{color:#f00} .box:hover{background:#00f} .grow{height:10px} .grow:hover{height:50px} .tip:hover::after{content:'!'}</style>"
                             "<body style='margin:0'><div class=box style='height:20px'></div><a href=x>link</a>"
                             "<div id=grow class=grow></div><div id=after class=tip>t</div><div style='height:100px'></div>", fonts);
        auto colorAt = [&](int x, int y) { return colorString(render(*page).pixel(x, y)); };
        expectEqual("not hovered", colorAt(5, 5), "255,255,255,255");
        expect("hovering a box repaints", page->hover(5, 5, 0));
        expectEqual("hover background", colorAt(5, 5), "0,0,255,255");
        expect("same element: nothing to do", !page->hover(6, 6, 0));
        expect("leaving repaints", page->hover(5, 500, 0));
        expectEqual("hover is gone", colorAt(5, 5), "255,255,255,255");
        float before = page->contentHeight();
        float growY = page->elementRect(*page->elementById("grow"))->y;
        expect("hover that changes size", page->hover(5, growY + 5, 0));
        expectEqual("relayout after hover", page->contentHeight() - before, 40.f);
        page->hover(-1, 0, 0);
        expectEqual("size back", page->contentHeight(), before);
        float tipY = page->elementRect(*page->elementById("after"))->y;
        expect("generated content on hover", page->hover(2, tipY + 2, 0));
        bool bang = false;
        for (const auto& item : page->displayList().items)
            bang = bang || (item.kind == paint::DisplayItem::Kind::Text && item.text.find('!') != std::string::npos);
        expect("::after appears", bang);
    }
    {
        auto page = pageFrom("<p>no hover rules</p>", fonts);
        expect("pages without :hover rules skip the work", !page->hover(5, 5, 0));
    }

    // --- Text selection (8px per character at 16px, lines 20px apart) ---
    {
        auto page = pageFrom("<body style='margin:0'><p style='margin:0'>hello world</p><p style='margin:0'>second line</p>", fonts);
        auto start = page->textPositionAt(8 * 3 + 1, 5, 0);
        expect("position in the first line", start && start->offset == 3);
        auto end = page->textPositionAt(8 * 6 + 1, 25, 0);
        expect("position in the second line", end && end->offset == 6 && end->item > start->item);
        page->setSelection(*start, *end);
        expectEqual("selected text across lines", page->selectedText(), "lo world\nsecond");
        expectEqual("one highlight per line", page->selectionRects().size(), size_t { 2 });
        page->setSelection(*end, *start);
        expectEqual("backwards selection", page->selectedText(), "lo world\nsecond");
        auto below = page->textPositionAt(500, 300, 0);
        expect("below everything: the end of the last line", below && below->offset == 11);
        expect("double-click selects a word", page->selectWordAt(8 * 8, 5, 0));
        expectEqual("the word", page->selectedText(), "world");
        page->selectAll();
        expectEqual("select all", page->selectedText(), "hello world\nsecond line");
        page->clearSelection();
        expect("cleared", !page->hasSelection() && page->selectionRects().empty());
        page->setSelection(*start, *start);
        expect("an empty selection is no selection", !page->hasSelection());
    }

    // --- Zoom and device scale ---
    {
        auto page = pageFrom("<body style='margin:0'><div style='height:100px'></div><a href=/z>zoomed link</a>", fonts);
        float height = page->contentHeight();
        layout::Viewport window { 800, 600 };
        page->setZoom(2, 1, window);
        expectEqual("zoom doubles the page height", page->contentHeight(), height * 2);
        expect("the link moved with the zoom", page->linkAt(10, 210, 0) && !page->linkAt(10, 105, 0));
        expectEqual("zoomed display list", page->displayList().height, height * 2);
        bool textBig = false;
        for (const auto& item : page->displayList().items)
            textBig = textBig || (item.kind == paint::DisplayItem::Kind::Text && item.font && item.font->size() == 32);
        expect("text is drawn with a bigger font", textBig);
        page->setZoom(2, 1.5f, window);
        expectEqual("device scale only changes drawing", page->contentHeight(), height * 2);
        expectEqual("drawing is 3x", page->displayList().height, height * 3);
        page->setZoom(1, 1, window);
        expectEqual("back to 100%", page->contentHeight(), height);
        expect("display list unscaled", page->displayList().height == height);
    }

    // --- Page: links and anchors ---
    {
        auto page = pageFrom("<body style='margin:0'><p style='margin:0'>go <a href='/next?x=1'>here</a></p>"
                             "<div style='height:500px'></div><h2 id=sec style='margin:0'>Section</h2>"
                             "<p>see <span id=inline>this</span></p>", fonts);
        auto link = page->linkAt(30, 5); // "go " is 24px wide; "here" starts at 24
        expectEqual("link under point", link ? link->serialize() : "<none>", "https://test.example/next?x=1");
        expect("no link over plain text", !page->linkAt(5, 5));
        expect("no link far away", !page->linkAt(150, 300));
        auto anchor = page->anchorPosition("sec");
        expectEqual("anchor position", anchor ? *anchor : -1.f, 520.f);
        expect("inline anchor found", page->anchorPosition("inline").has_value());
        expect("missing anchor", !page->anchorPosition("nope"));
        expectEqual("title-less page", page->title(), "");
    }
    {
        auto page = pageFrom("<title>  My\n  Page </title>", fonts);
        expectEqual("title collapses whitespace", page->title(), "My Page");
    }

    return test::summary("paint");
}
