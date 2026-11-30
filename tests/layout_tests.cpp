// Layout tests use a fake font where every character is half the font size
// wide (8px at 16px), ascent 0.8em, descent 0.2em and "normal" line height
// 1.25em (20px at 16px). That makes every expected number easy to work out.

#include <cmath>
#include <map>
#include <string>

#include "Test.h"
#include "talon/css/StyleResolver.h"
#include "talon/html/Parser.h"
#include "talon/layout/Layout.h"

using namespace talon;
using test::expect;
using test::expectEqual;

namespace {

class FakeFont final : public layout::Font {
public:
    explicit FakeFont(float size) : m_size(size) {}
    float measure(std::string_view text) const override { return static_cast<float>(text.size()) * m_size / 2; }
    float ascent() const override { return m_size * 0.8f; }
    float descent() const override { return m_size * 0.2f; }
    float lineSpacing() const override { return m_size * 1.25f; }
    float size() const override { return m_size; }

private:
    float m_size;
};

class FakeFonts final : public layout::FontProvider {
public:
    const layout::Font& font(const layout::FontDescription& d) override
    {
        auto& slot = m_fonts[d.size];
        if (!slot)
            slot = std::make_unique<FakeFont>(d.size);
        return *slot;
    }

private:
    std::map<float, std::unique_ptr<FakeFont>> m_fonts;
};

struct Page {
    std::unique_ptr<dom::Document> document;
    std::unique_ptr<css::StyledNode> styled;
    std::unique_ptr<layout::LayoutBox> root;
    FakeFonts fonts;
};

std::unique_ptr<Page> load(std::string_view html, std::string_view css = "", float width = 800)
{
    auto page = std::make_unique<Page>();
    page->document = html::Parser(html).parse();
    css::StyleResolver resolver;
    resolver.addStylesheet(css::parseStylesheet(css));
    page->styled = resolver.resolve(*page->document);
    page->root = layout::layoutDocument(*page->styled, { width, 600 }, page->fonts);
    return page;
}

const layout::LayoutBox* findBox(const layout::LayoutBox& box, std::string_view id)
{
    if (const dom::Element* e = box.element()) {
        if (const std::string* v = e->getAttribute("id"); v && *v == id)
            return &box;
    }
    for (const auto& child : box.children) {
        if (auto found = findBox(*child, id))
            return found;
    }
    for (const auto& line : box.lines) {
        for (const auto& f : line.fragments) {
            if (f.box) {
                if (auto found = findBox(*f.box, id))
                    return found;
            }
        }
    }
    return nullptr;
}

// The first InlineRun inside the box with the given id.
const layout::LayoutBox* linesOf(const layout::LayoutBox* box)
{
    if (!box)
        return nullptr;
    for (const auto& child : box->children) {
        if (child->kind == layout::LayoutBox::Kind::InlineRun)
            return child.get();
    }
    return nullptr;
}

std::string rect(const layout::Rect& r)
{
    return std::to_string(static_cast<int>(r.x)) + "," + std::to_string(static_cast<int>(r.y)) + " "
        + std::to_string(static_cast<int>(r.width)) + "x" + std::to_string(static_cast<int>(r.height));
}

std::string borderBoxOf(std::string_view html, std::string_view css, std::string_view id, float width = 800)
{
    auto page = load(html, css, width);
    auto box = findBox(*page->root, id);
    return box ? rect(box->borderBox()) : "<missing>";
}

} // namespace

int main()
{
    const char* reset = "body { margin: 0 }";

    // --- Block layout ---
    expectEqual("body has 8px margin", borderBoxOf("<body id=b>", "", "b"), "8,8 784x0");
    expectEqual("block fills width", borderBoxOf("<div id=d></div>", reset, "d"), "0,0 800x0");
    expectEqual("explicit size", borderBoxOf("<div id=d></div>", "body{margin:0} div{width:100px;height:50px}", "d"), "0,0 100x50");
    expectEqual("percent width", borderBoxOf("<div id=d></div>", "body{margin:0} div{width:50%}", "d"), "0,0 400x0");
    expectEqual("padding and border grow the box",
                borderBoxOf("<div id=d></div>", "body{margin:0} div{width:100px;padding:10px;border:2px solid}", "d"), "0,0 124x24");
    expectEqual("border-box sizing",
                borderBoxOf("<div id=d></div>", "body{margin:0} div{width:100px;padding:10px;border:2px solid;box-sizing:border-box}", "d"), "0,0 100x24");
    expectEqual("margin auto centers", borderBoxOf("<div id=d></div>", "body{margin:0} div{width:200px;margin:0 auto}", "d"), "300,0 200x0");
    expectEqual("margin-left auto", borderBoxOf("<div id=d></div>", "body{margin:0} div{width:200px;margin-left:auto}", "d"), "600,0 200x0");
    expectEqual("max-width", borderBoxOf("<div id=d></div>", "body{margin:0} div{max-width:300px}", "d"), "0,0 300x0");
    expectEqual("min-height", borderBoxOf("<div id=d></div>", "body{margin:0} div{min-height:40px}", "d"), "0,0 800x40");
    expectEqual("border without style has no width", borderBoxOf("<div id=d></div>", "body{margin:0} div{border-width:5px}", "d"), "0,0 800x0");
    expectEqual("em padding", borderBoxOf("<div id=d></div>", "body{margin:0} div{font-size:20px;padding:1em}", "d"), "0,0 800x40");

    expectEqual("blocks stack", borderBoxOf("<div style='height:30px'></div><div id=d></div>", reset, "d"), "0,30 800x0");
    expectEqual("sibling margins collapse",
                borderBoxOf("<div style='margin-bottom:20px'></div><div id=d style='margin-top:30px'></div>", reset, "d"), "0,30 800x0");
    expectEqual("negative margins add",
                borderBoxOf("<div style='margin-bottom:20px'></div><div id=d style='margin-top:-5px'></div>", reset, "d"), "0,15 800x0");
    expectEqual("parent height wraps children",
                borderBoxOf("<div id=d><div style='height:10px'></div><div style='height:15px'></div></div>", reset, "d"), "0,0 800x25");
    expectEqual("display none takes no space",
                borderBoxOf("<div style='display:none;height:99px'></div><div id=d></div>", reset, "d"), "0,0 800x0");

    // --- Inline layout ---
    {
        auto page = load("<p id=p>Hello world</p>", "body{margin:0} p{margin:0}");
        auto run = linesOf(findBox(*page->root, "p"));
        expect("p has lines", run && run->lines.size() == 1);
        if (run && run->lines.size() == 1) {
            const auto& f = run->lines[0].fragments;
            expectEqual("one merged fragment", f.size(), 1u);
            expectEqual("fragment text", f[0].text, "Hello world");
            expectEqual("text width", f[0].rect.width, 88.f); // 11 chars * 8px
            expectEqual("line height", run->lines[0].rect.height, 20.f);
            expect("baseline = half-leading 2 + ascent 12.8", std::abs(f[0].baseline - 14.8f) < 0.01f);
        }
        expectEqual("p height is one line", rect(findBox(*page->root, "p")->borderBox()), "0,0 800x20");
    }
    {
        auto page = load("<p id=p>Hello <b>world</b>!</p>", "body{margin:0} p{margin:0}");
        auto run = linesOf(findBox(*page->root, "p"));
        if (run && !run->lines.empty()) {
            const auto& f = run->lines[0].fragments;
            expectEqual("styled runs split fragments", f.size(), 3u);
            if (f.size() == 3) {
                expectEqual("second fragment x", f[1].rect.x, 48.f); // "Hello " = 6 chars
                expectEqual("third fragment x", f[2].rect.x, 88.f);  // no space before "!"
            }
        }
    }
    {
        // 80px wide: "aaaa bbbb" is 72px, adding " cccc" would be 112px.
        auto page = load("<div id=d>aaaa bbbb cccc</div>", "body{margin:0} div{width:80px}");
        auto run = linesOf(findBox(*page->root, "d"));
        expect("wraps into 2 lines", run && run->lines.size() == 2);
        if (run && run->lines.size() == 2) {
            expectEqual("first line", run->lines[0].fragments[0].text, "aaaa bbbb");
            expectEqual("second line", run->lines[1].fragments[0].text, "cccc");
            expectEqual("second line y", run->lines[1].rect.y, 20.f);
        }
        expectEqual("div grows with lines", rect(findBox(*page->root, "d")->borderBox()), "0,0 80x40");
    }
    {
        auto page = load("<div id=d>a<br>b<br><br>c</div>", reset);
        auto run = linesOf(findBox(*page->root, "d"));
        expectEqual("br breaks lines (incl. empty line)", run ? run->lines.size() : 0u, 4u);
    }
    {
        auto page = load("<div id=d>   lots    of\n\n   space   </div>", reset);
        auto run = linesOf(findBox(*page->root, "d"));
        if (run && !run->lines.empty())
            expectEqual("whitespace collapses", run->lines[0].fragments[0].text, "lots of space");
    }
    {
        auto page = load("<pre id=d>a  b\n  c</pre>", "body{margin:0} pre{margin:0}");
        auto run = linesOf(findBox(*page->root, "d"));
        expect("pre keeps lines", run && run->lines.size() == 2);
        if (run && run->lines.size() == 2) {
            expectEqual("pre keeps spaces", run->lines[0].fragments[0].text, "a  b");
            expectEqual("pre keeps indent", run->lines[1].fragments[0].text, "  c");
        }
    }
    {
        auto page = load("<div id=d>abcd</div>", "body{margin:0} div{text-align:center}");
        auto run = linesOf(findBox(*page->root, "d"));
        if (run && !run->lines.empty())
            expectEqual("text-align center", run->lines[0].fragments[0].rect.x, 384.f); // (800 - 32) / 2
    }
    {
        auto page = load("<div id=d>abcd</div>", "body{margin:0} div{text-align:right}");
        auto run = linesOf(findBox(*page->root, "d"));
        if (run && !run->lines.empty())
            expectEqual("text-align right", run->lines[0].fragments[0].rect.x, 768.f);
    }
    {
        auto page = load("<div id=d>x</div>", "body{margin:0} div{line-height:2}");
        auto run = linesOf(findBox(*page->root, "d"));
        if (run && !run->lines.empty())
            expectEqual("unitless line-height", run->lines[0].rect.height, 32.f);
    }
    {
        auto page = load("<div id=d>x</div>", "body{margin:0} div{text-transform:uppercase}");
        auto run = linesOf(findBox(*page->root, "d"));
        if (run && !run->lines.empty())
            expectEqual("text-transform", run->lines[0].fragments[0].text, "X");
    }

    // --- Mixed and atomic content ---
    {
        auto page = load("<div id=d>text<p id=p>para</p>more</div>", "body{margin:0} p{margin:0}");
        auto d = findBox(*page->root, "d");
        expectEqual("anonymous blocks around a block", d ? d->children.size() : 0u, 3u);
        expectEqual("block between lines", rect(findBox(*page->root, "p")->borderBox()), "0,20 800x20");
    }
    expectEqual("whitespace between blocks makes no lines",
                borderBoxOf("<div id=d>\n  <p style='margin:0'>a</p>\n  <p style='margin:0'>b</p>\n</div>", reset, "d"), "0,0 800x40");
    expectEqual("inline-block shrinks to fit",
                borderBoxOf("<div><span id=s style='display:inline-block'>abc</span></div>", reset, "s"), "0,0 24x20");
    expectEqual("inline-block after text",
                borderBoxOf("<div>ab <span id=s style='display:inline-block;padding:2px'>c</span></div>", reset, "s"), "24,0 12x24");
    expectEqual("img uses attributes", borderBoxOf("<p><img id=i width=40 height=30></p>", "body,p{margin:0}", "i"), "0,0 40x30");
    expectEqual("img css size wins", borderBoxOf("<img id=i width=40 height=30 style='width:10px;height:5px'>", reset, "i"), "0,9 10x5");
    expectEqual("block img", borderBoxOf("<img id=i width=40 height=30 style='display:block'>", reset, "i"), "0,0 40x30");
    expectEqual("table cells side by side",
                borderBoxOf("<table><tr><td>aa</td><td id=c>bb</td></tr></table>", "body{margin:0} td{padding:0}", "c"), "20,2 16x20"); // 2px border-spacing

    // --- Flexbox ---
    const char* flexReset = "body{margin:0}";
    expectEqual("flex row places items side by side",
                borderBoxOf("<div style='display:flex'><div style='width:100px'></div><div id=b style='width:100px'></div></div>", flexReset, "b"), "100,0 100x0");
    expectEqual("text becomes an anonymous item",
                borderBoxOf("<div style='display:flex'>abc<span id=s>de</span></div>", flexReset, "s"), "24,0 16x20");
    expectEqual("flex: 1 with gap shares the space",
                borderBoxOf("<div style='display:flex;gap:20px'><div style='flex:1'></div><div style='flex:1'></div><div id=c style='flex:1'></div></div>", flexReset, "c"), "546,0 253x0");
    expectEqual("flex-grow ratio",
                borderBoxOf("<div style='display:flex'><div style='flex-grow:1'></div><div id=b style='flex-grow:3'></div></div>", flexReset, "b"), "200,0 600x0");
    expectEqual("justify-content: center",
                borderBoxOf("<div style='display:flex;justify-content:center'><div id=a style='width:100px'></div><div style='width:100px'></div></div>", flexReset, "a"), "300,0 100x0");
    expectEqual("justify-content: space-between",
                borderBoxOf("<div style='display:flex;justify-content:space-between'><div style='width:100px'></div><div id=b style='width:100px'></div><div style='width:100px'></div></div>", flexReset, "b"), "350,0 100x0");
    expectEqual("align-items: center",
                borderBoxOf("<div style='display:flex;height:100px;align-items:center'><div id=a style='height:20px;width:10px'></div></div>", flexReset, "a"), "0,40 10x20");
    expectEqual("align-self: flex-end",
                borderBoxOf("<div style='display:flex;height:100px'><div id=a style='height:20px;width:10px;align-self:flex-end'></div></div>", flexReset, "a"), "0,80 10x20");
    expectEqual("stretch to the tallest item",
                borderBoxOf("<div style='display:flex'><div id=a>x</div><div style='height:50px'></div></div>", flexReset, "a"), "0,0 8x50");
    expectEqual("column stacks and stretches",
                borderBoxOf("<div style='display:flex;flex-direction:column'><div style='height:10px'></div><div id=b style='height:20px'></div></div>", flexReset, "b"), "0,10 800x20");
    expectEqual("column with align-items: center",
                borderBoxOf("<div style='display:flex;flex-direction:column;align-items:center'><div id=a>abcd</div></div>", flexReset, "a"), "384,0 32x20");
    expectEqual("column grows into a fixed height",
                borderBoxOf("<div style='display:flex;flex-direction:column;height:100px'><div style='height:10px'></div><div id=b style='flex:1'></div></div>", flexReset, "b"), "0,10 800x90");
    expectEqual("flex-wrap moves items to a new line",
                borderBoxOf("<div style='display:flex;flex-wrap:wrap'><div style='width:300px;height:10px'></div><div style='width:300px;height:10px'></div><div id=c style='width:300px;height:10px'></div></div>", flexReset, "c"), "0,10 300x10");
    expectEqual("margin-left: auto pushes right",
                borderBoxOf("<div style='display:flex'><div style='width:100px'></div><div id=b style='width:100px;margin-left:auto'></div></div>", flexReset, "b"), "700,0 100x0");
    expectEqual("items shrink to fit",
                borderBoxOf("<div style='display:flex'><div style='width:400px'></div><div id=b style='width:400px'></div><div style='width:400px'></div></div>", flexReset, "b"), "266,0 266x0");
    expectEqual("flex: none doesn't shrink",
                borderBoxOf("<div style='display:flex'><div style='width:500px;flex:none'></div><div id=b style='width:500px;flex:none'></div></div>", flexReset, "b"), "500,0 500x0");
    expectEqual("never narrower than the longest word",
                borderBoxOf("<div style='display:flex;width:50px'><div id=a style='flex:1 1 0'>aaaaaaaaaa</div></div>", flexReset, "a"), "0,0 80x20");
    expectEqual("order",
                borderBoxOf("<div style='display:flex'><div id=a style='order:2;width:10px'></div><div style='width:10px'></div></div>", flexReset, "a"), "10,0 10x0");
    expectEqual("row-reverse",
                borderBoxOf("<div style='display:flex;flex-direction:row-reverse'><div id=a style='width:100px'></div><div style='width:100px'></div></div>", flexReset, "a"), "700,0 100x0");
    expectEqual("flex container height from its items",
                borderBoxOf("<div id=c style='display:flex'><div>a</div><div>b<br>c</div></div>", flexReset, "c"), "0,0 800x40");
    expectEqual("inline-flex shrinks to its items",
                borderBoxOf("<p><span id=f style='display:inline-flex'><span>ab</span><span>cd</span></span></p>", "body,p{margin:0}", "f"), "0,0 32x20");

    // --- Floats ---
    {
        auto page = load("<div id=c><div id=f style='float:left;width:100px;height:50px'></div>aaaa bbbb</div>", flexReset);
        expectEqual("float placed at the left", rect(findBox(*page->root, "f")->borderBox()), "0,0 100x50");
        auto run = linesOf(findBox(*page->root, "c"));
        if (run && !run->lines.empty())
            expectEqual("text flows beside the float", run->lines[0].fragments[0].rect.x, 100.f);
        expectEqual("normal parents don't grow around floats", rect(findBox(*page->root, "c")->borderBox()), "0,0 800x20");
    }
    {
        // 120px wide, 100px float, 30px tall: the first two lines sit beside it.
        auto page = load("<div id=c style='width:120px'><div style='float:left;width:100px;height:30px'></div>aaaa bbbb cccc dddd</div>", flexReset);
        auto run = linesOf(findBox(*page->root, "c"));
        expect("three lines", run && run->lines.size() == 3);
        if (run && run->lines.size() == 3) {
            expectEqual("line beside float", run->lines[1].fragments[0].rect.x, 100.f);
            expectEqual("line below float starts at the edge", run->lines[2].fragments[0].rect.x, 0.f);
            expectEqual("full width below the float", run->lines[2].fragments[0].text, "cccc dddd");
        }
    }
    expectEqual("float right", borderBoxOf("<div id=f style='float:right;width:100px;height:10px'></div>", flexReset, "f"), "700,0 100x10");
    expectEqual("floats stack side by side",
                borderBoxOf("<div style='float:left;width:100px;height:10px'></div><div id=f style='float:left;width:100px;height:10px'></div>", flexReset, "f"), "100,0 100x10");
    expectEqual("float drops below when there's no room",
                borderBoxOf("<div style='width:150px'><div style='float:left;width:100px;height:10px'></div><div id=f style='float:left;width:100px;height:10px'></div></div>", flexReset, "f"), "0,10 100x10");
    expectEqual("clear moves below floats",
                borderBoxOf("<div style='float:left;width:100px;height:50px'></div><div id=b style='clear:both'></div>", flexReset, "b"), "0,50 800x0");
    expectEqual("overflow: hidden contains floats",
                borderBoxOf("<div id=c style='overflow:hidden'><div style='float:left;width:10px;height:40px'></div></div>", flexReset, "c"), "0,0 800x40");
    expectEqual("display: flow-root contains floats",
                borderBoxOf("<div id=c style='display:flow-root'><div style='float:left;width:10px;height:40px'></div></div>", flexReset, "c"), "0,0 800x40");
    expectEqual("floats shrink to fit", borderBoxOf("<div id=f style='float:left'>abc</div>", flexReset, "f"), "0,0 24x20");
    expectEqual("new formatting context sits beside a float",
                borderBoxOf("<div style='float:left;width:100px;height:50px'></div><div id=b style='overflow:hidden'>x</div>", flexReset, "b"), "100,0 700x20");
    expectEqual("floated inline element is a block",
                borderBoxOf("<p><span id=f style='float:right;width:50px'>x</span>text</p>", "body,p{margin:0}", "f"), "750,0 50x20");

    // --- Positioning ---
    const char* posReset = "body{margin:0}";
    {
        auto page = load("<div id=a style='position:relative;top:10px;left:5px;height:20px'></div><div id=b style='height:5px'></div>", posReset);
        expectEqual("relative shifts the box", rect(findBox(*page->root, "a")->borderBox()), "5,10 800x20");
        expectEqual("relative doesn't move siblings", rect(findBox(*page->root, "b")->borderBox()), "0,20 800x5");
    }
    expectEqual("relative with right/bottom",
                borderBoxOf("<div id=a style='position:relative;right:5px;bottom:3px;height:20px'></div>", posReset, "a"), "-5,-3 800x20");
    const char* box100 = "<div style='position:relative;height:100px;padding:10px'>";
    expectEqual("absolute against the padding box",
                borderBoxOf(std::string(box100) + "<div id=a style='position:absolute;top:5px;left:7px;width:20px;height:10px'></div></div>", posReset, "a"), "7,5 20x10");
    expectEqual("absolute right/bottom",
                borderBoxOf(std::string(box100) + "<div id=a style='position:absolute;right:0;bottom:0;width:20px;height:10px'></div></div>", posReset, "a"), "780,110 20x10");
    expectEqual("absolute takes no space",
                borderBoxOf(std::string(box100) + "<div style='position:absolute;height:50px;width:5px'></div><div id=b style='height:5px'></div></div>", posReset, "b"), "10,10 780x5");
    expectEqual("left + right stretch",
                borderBoxOf(std::string(box100) + "<div id=a style='position:absolute;left:10px;right:10px;height:5px'></div></div>", posReset, "a"), "10,10 780x5"); // no top: static y
    expectEqual("inset: 0 fills the containing block",
                borderBoxOf(std::string(box100) + "<div id=a style='position:absolute;inset:0'></div></div>", posReset, "a"), "0,0 800x120");
    expectEqual("margin: auto centers",
                borderBoxOf(std::string(box100) + "<div id=a style='position:absolute;left:0;right:0;width:100px;height:5px;margin:0 auto'></div></div>", posReset, "a"), "350,10 100x5");
    expectEqual("absolute shrinks to fit",
                borderBoxOf(std::string(box100) + "<div id=a style='position:absolute;top:0;left:0'>abc</div></div>", posReset, "a"), "0,0 24x20");
    expectEqual("percent insets",
                borderBoxOf(std::string(box100) + "<div id=a style='position:absolute;left:50%;top:50%;width:10px;height:10px'></div></div>", posReset, "a"), "400,60 10x10");
    expectEqual("static position without insets",
                borderBoxOf("<div style='position:relative'><div style='height:30px'></div><div id=a style='position:absolute;width:5px;height:5px'></div></div>", posReset, "a"), "0,30 5x5");
    expectEqual("no positioned ancestor: the viewport",
                borderBoxOf("<div><div id=a style='position:absolute;bottom:0;left:0;width:10px;height:10px'></div></div>", posReset, "a"), "0,590 10x10");
    expectEqual("nearest positioned ancestor wins",
                borderBoxOf("<div style='position:relative;margin-top:50px'><div><div id=a style='position:absolute;top:0;left:0;width:1px;height:1px'></div></div></div>", posReset, "a"), "0,50 1x1");
    {
        auto page = load("<div style='position:relative;margin-top:50px'><div id=a style='position:fixed;top:0;right:0;width:10px;height:10px'></div></div>", posReset);
        auto a = findBox(*page->root, "a");
        expectEqual("fixed uses the viewport", rect(a->borderBox()), "790,0 10x10");
        expect("fixed is flagged", a->fixed);
    }
    expectEqual("absolute child isn't a flex item",
                borderBoxOf("<div style='display:flex;position:relative'><div style='position:absolute;width:50px'></div><div id=b style='width:10px'></div></div>", posReset, "b"), "0,0 10x0");
    expectEqual("absolute inside a relative flex item",
                borderBoxOf("<div style='display:flex'><div style='width:100px'></div><div style='position:relative;width:100px;height:10px'><span id=a style='position:absolute;left:5px;top:2px'>x</span></div></div>", posReset, "a"), "105,2 8x20");
    expectEqual("relative moves its absolute children too",
                borderBoxOf("<div style='position:relative;left:20px;height:10px'><div id=a style='position:absolute;left:0;top:0;width:5px;height:5px'></div></div>", posReset, "a"), "20,0 5x5");

    // --- Grid ---
    const char* gridReset = "body{margin:0} .g{display:grid} .g>div{height:10px}";
    auto grid = [&](std::string_view columns, std::string_view items, std::string_view id, std::string_view extra = "") {
        return borderBoxOf("<div class=g style='grid-template-columns:" + std::string(columns) + ";" + std::string(extra) + "'>" + std::string(items) + "</div>",
                           gridReset, id);
    };
    const char* three = "<div id=a></div><div id=b></div><div id=c></div>";
    expectEqual("fixed columns", grid("100px 200px", three, "b"), "100,0 200x10");
    expectEqual("wraps to the next row", grid("100px 200px", three, "c"), "0,10 100x10");
    expectEqual("fr columns", grid("1fr 3fr", three, "b"), "200,0 600x10");
    expectEqual("gap", grid("1fr 1fr", three, "b", "gap:20px"), "410,0 390x10");
    expectEqual("row gap", grid("1fr 1fr", three, "c", "gap:5px 20px"), "0,15 390x10");
    expectEqual("repeat()", grid("repeat(3, 1fr)", three, "c"), "533,0 266x10");
    expectEqual("auto-fill", grid("repeat(auto-fill, minmax(200px, 1fr))", three, "b"), "200,0 200x10");
    expectEqual("auto-fit grows the used columns", grid("repeat(auto-fit, minmax(200px, 1fr))", three, "b"), "266,0 266x10");
    expectEqual("auto column fits its content",
                borderBoxOf("<div class=g style='grid-template-columns:auto 1fr'><span>abcd</span><span id=b>x</span></div>", "body{margin:0} .g{display:grid}", "b"), "32,0 768x20");
    expectEqual("minmax grows to its max",
                grid("minmax(100px, 200px) 1fr", three, "b"), "200,0 600x10");
    expectEqual("explicit placement",
                grid("100px 100px 100px", "<div></div><div id=x style='grid-column:3;grid-row:2'></div>", "x"), "200,10 100x10");
    expectEqual("span to the last line", grid("100px 100px 100px", "<div id=x style='grid-column:1 / -1'></div>", "x"), "0,0 300x10");
    expectEqual("span 2", grid("100px 100px 100px", "<div></div><div id=x style='grid-column:span 2'></div>", "x"), "100,0 200x10");
    expectEqual("auto placement skips taken cells",
                grid("100px 100px", "<div style='grid-column:1;grid-row:1'></div><div id=x></div>", "x"), "100,0 100x10");
    {
        std::string page = "<div class=g style=\"grid-template-columns:100px 1fr;grid-template-areas:'head head' 'nav main'\">"
                           "<div id=m style='grid-area:main'></div><div id=n style='grid-area:nav'></div><div id=h style='grid-area:head'></div></div>";
        expectEqual("area: head spans both columns", borderBoxOf(page, gridReset, "h"), "0,0 800x10");
        expectEqual("area: nav", borderBoxOf(page, gridReset, "n"), "0,10 100x10");
        expectEqual("area: main", borderBoxOf(page, gridReset, "m"), "100,10 700x10");
    }
    expectEqual("rows stretch items",
                borderBoxOf("<div class=g style='grid-template-columns:1fr 1fr'><div style='height:50px'></div><div id=b></div></div>", "body{margin:0} .g{display:grid}", "b"), "400,0 400x50");
    expectEqual("align-items: center",
                borderBoxOf("<div class=g style='height:100px;align-items:center'><div id=a style='height:20px'></div></div>", "body{margin:0} .g{display:grid}", "a"), "0,40 800x20");
    expectEqual("place-items: center",
                borderBoxOf("<div class=g style='height:100px;place-items:center'><div id=a>abcd</div></div>", "body{margin:0} .g{display:grid}", "a"), "384,40 32x20");
    expectEqual("justify-items: start shrinks items",
                borderBoxOf("<div class=g style='justify-items:start'><div id=a>abc</div></div>", "body{margin:0} .g{display:grid}", "a"), "0,0 24x20");
    expectEqual("fixed rows", grid("1fr", "<div></div><div id=b></div>", "b", "grid-template-rows:30px 40px"), "0,30 800x10");
    expectEqual("grid-template shorthand",
                borderBoxOf("<div class=g style='grid-template: 30px 1fr / 100px minmax(0,1fr)'><div></div><div id=b></div><div id=c></div></div>", gridReset, "b"), "100,0 700x10");
    expectEqual("grid-template with areas",
                borderBoxOf("<div class=g style=\"grid-template: 'a b' 25px 'c c' / 50px 1fr\"><div id=c style='grid-area:c'></div><div style='grid-area:a'></div></div>", gridReset, "c"), "0,25 800x10");
    expectEqual("inline-grid shrinks to its columns",
                borderBoxOf("<p><span id=g style='display:inline-grid;grid-template-columns:50px 50px'><span>a</span><span>b</span></span></p>", "body,p{margin:0}", "g"), "0,0 100x20");

    // --- Tables ---
    const char* tableReset = "body{margin:0} td,th{padding:0}";
    const char* basic = "<table><tr><td>aa</td><td id=b>bbbb</td></tr><tr><td id=c>c</td><td>d</td></tr></table>";
    expectEqual("cells line up in columns", borderBoxOf(basic, tableReset, "b"), "20,2 32x20");
    expectEqual("columns are shared by all rows", borderBoxOf(basic, tableReset, "c"), "2,24 16x20");
    expectEqual("table shrinks to its columns",
                borderBoxOf("<table id=t><tr><td>aa</td><td>bbbb</td></tr></table>", tableReset, "t"), "0,0 54x24");
    const char* collapse = "body{margin:0} td,th{padding:0} table{border-collapse:collapse}";
    expectEqual("border-collapse: no spacing", borderBoxOf(basic, collapse, "b"), "16,0 32x20");
    expectEqual("width: 100% shares the extra by content",
                borderBoxOf("<table style='width:100%'><tr><td>aa</td><td id=b>bbbb</td></tr></table>", collapse, "b"), "266,0 533x20");
    expectEqual("colspan",
                borderBoxOf("<table><tr><td>aa</td><td>bbbb</td></tr><tr><td id=x colspan=2>c</td></tr></table>", collapse, "x"), "0,20 48x20");
    expectEqual("rowspan",
                borderBoxOf("<table><tr><td id=x rowspan=2>a</td><td>b</td></tr><tr><td>c</td></tr></table>", collapse, "x"), "0,0 8x40");
    expectEqual("vertical-align: middle by default",
                borderBoxOf("<table><tr><td style='height:60px'>a</td><td><span id=s style='display:inline-block'>x</span></td></tr></table>", collapse, "s"), "8,17 8x20"); // line is 25.2px: (60 - 25.2) / 2
    expectEqual("vertical-align: top",
                borderBoxOf("<table><tr><td style='height:60px'>a</td><td style='vertical-align:top'><span id=s style='display:inline-block'>x</span></td></tr></table>", collapse, "s"), "8,0 8x20");
    expectEqual("cellpadding attribute",
                borderBoxOf("<table cellpadding=5 style='border-collapse:collapse'><tr><td id=a>x</td></tr></table>", "body{margin:0}", "a"), "0,0 18x30");
    expectEqual("width attribute", borderBoxOf("<table id=t width=200><tr><td>x</td></tr></table>", collapse, "t"), "0,0 200x20");
    expectEqual("align=center", borderBoxOf("<table id=t width=200 align=center><tr><td>x</td></tr></table>", collapse, "t"), "300,0 200x20");
    expectEqual("never narrower than the longest word",
                borderBoxOf("<div style='width:50px'><table id=t><tr><td>aaaaaaaaaa</td></tr></table></div>", collapse, "t"), "0,0 80x20");
    expectEqual("<center> centers a table",
                borderBoxOf("<center><table id=t width=200><tr><td>x</td></tr></table></center>", collapse, "t"), "300,0 200x20");
    expectEqual("caption on top",
                borderBoxOf("<table><caption>cap</caption><tr><td id=a>x</td></tr></table>", collapse, "a"), "0,20 8x20");
    expectEqual("thead and tbody rows",
                borderBoxOf("<table><thead><tr><th>h</th></tr></thead><tbody><tr><td id=a>x</td></tr></tbody></table>", collapse, "a"), "0,20 8x20");

    // --- Transforms, spacing, inside markers ---
    expectEqual("translate px", borderBoxOf("<div id=a style='width:10px;height:10px;transform:translate(5px, 7px)'></div>", flexReset, "a"), "5,7 10x10");
    expectEqual("translate % of the box", borderBoxOf("<div id=a style='width:40px;height:20px;transform:translate(-50%, -50%)'></div>", flexReset, "a"), "-20,-10 40x20");
    expectEqual("translateY", borderBoxOf("<div id=a style='width:10px;height:10px;transform:translateY(3px) rotate(45deg)'></div>", flexReset, "a"), "0,3 10x10");
    expectEqual("centering trick",
                borderBoxOf("<div style='position:relative;width:200px;height:100px'><div id=a style='position:absolute;left:50%;top:50%;width:40px;height:20px;transform:translate(-50%,-50%)'></div></div>", flexReset, "a"),
                "80,40 40x20");
    expectEqual("translate doesn't move siblings",
                borderBoxOf("<div style='height:10px;transform:translateY(50px)'></div><div id=b style='height:5px'></div>", flexReset, "b"), "0,10 800x5");
    expectEqual("letter-spacing widens text", borderBoxOf("<span id=s style='display:inline-block;letter-spacing:2px'>abc</span>", flexReset, "s"), "0,0 30x20");
    expectEqual("word-spacing widens spaces", borderBoxOf("<span id=s style='display:inline-block;word-spacing:10px'>a b</span>", flexReset, "s"), "0,0 34x20");
    {
        auto page = load("<ul style='list-style-position:inside;padding:0;margin:0'><li id=l>item</li></ul>", flexReset);
        auto run = linesOf(findBox(*page->root, "l"));
        expect("inside marker is text on the first line", run && !run->lines.empty() && run->lines[0].fragments[0].text.starts_with("\xE2\x80\xA2"));
    }

    return test::summary("layout");
}
