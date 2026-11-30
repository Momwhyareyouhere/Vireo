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
                borderBoxOf("<table><tr><td>aa</td><td id=c>bb</td></tr></table>", "body{margin:0} td{padding:0}", "c"), "16,0 16x20");

    return test::summary("layout");
}
