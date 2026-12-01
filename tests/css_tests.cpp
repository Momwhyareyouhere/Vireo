#include <string>

#include "Test.h"
#include "talon/css/Length.h"
#include "talon/css/StyleResolver.h"
#include "talon/html/Parser.h"

using namespace talon;
using test::expect;
using test::expectEqual;

namespace {

const dom::Element* findById(const dom::Node& node, std::string_view id)
{
    if (node.isElement()) {
        const auto& e = static_cast<const dom::Element&>(node);
        if (const std::string* v = e.getAttribute("id"); v && *v == id)
            return &e;
    }
    for (const auto& child : node.children()) {
        if (auto found = findById(*child, id))
            return found;
    }
    return nullptr;
}

const css::StyledNode* findStyled(const css::StyledNode& node, const dom::Node* target)
{
    if (node.node == target)
        return &node;
    for (const auto& child : node.children) {
        if (auto found = findStyled(*child, target))
            return found;
    }
    return nullptr;
}

// Parses `html`, applies `css`, and returns property `name` of element #id.
std::string styleOf(std::string_view html, std::string_view css, std::string_view id, std::string_view name)
{
    auto document = html::Parser(html).parse();
    css::StyleResolver resolver;
    resolver.addStylesheet(css::parseStylesheet(css));
    auto tree = resolver.resolve(*document);
    const dom::Element* element = findById(*document, id);
    const css::StyledNode* styled = element && tree ? findStyled(*tree, element) : nullptr;
    if (!styled)
        return "<not rendered>";
    const std::string* value = styled->style.get(name);
    return value ? *value : "<unset>";
}

bool selectorMatches(std::string_view html, std::string_view selector, std::string_view id)
{
    auto document = html::Parser(html).parse();
    auto parsed = css::parseSelector(selector);
    const dom::Element* element = findById(*document, id);
    return parsed && element && css::matches(*parsed, *element);
}

uint32_t specificity(std::string_view selector)
{
    auto parsed = css::parseSelector(selector);
    return parsed ? parsed->specificity : 0xFFFFFFFF;
}

// The ::before / ::after box generated for element #id: "<none>", or its
// text and the given property, like "Hi|red".
std::string generated(std::string_view html, std::string_view css, std::string_view id, std::string_view which, std::string_view property = "color")
{
    auto document = html::Parser(html).parse();
    css::StyleResolver resolver;
    resolver.addStylesheet(css::parseStylesheet(css));
    auto tree = resolver.resolve(*document);
    const dom::Element* element = findById(*document, id);
    const css::StyledNode* styled = element && tree ? findStyled(*tree, element) : nullptr;
    if (!styled || styled->children.empty())
        return "<none>";
    const auto& box = which == "before" ? *styled->children.front() : *styled->children.back();
    if (!box.node->isElement() || static_cast<const dom::Element&>(*box.node).tagName() != "::" + std::string(which))
        return "<none>";
    std::string text;
    for (const auto& child : box.children) {
        if (child->node->isText())
            text += static_cast<const dom::Text&>(*child->node).data();
    }
    const std::string* value = box.style.get(property);
    return text + "|" + (value ? *value : "<unset>");
}

} // namespace

int main()
{
    // --- Parsing ---
    auto sheet = css::parseStylesheet(R"(
        a{color:red} /* comment { } */
        b , i { color : blue !important ; margin: 0 }
        @media print { p { color: green } }
        @media screen and (min-width: 600px) { q { color: green } }
        @media (max-width: 600px) { s { color: green } }
        @import url("x.css");
        @font-face { font-family: x }
        p::before { content: "{" }
        bad:unknown-pseudo { color: red }
        em { }
    )");
    expectEqual("rule count", sheet.rules.size(), 4u); // a, (b, i), q, p::before
    if (sheet.rules.size() >= 2) {
        expectEqual("selector list", sheet.rules[1].selectors.size(), 2u);
        expect("important flag", sheet.rules[1].declarations[0].important);
        expectEqual("value trimmed", sheet.rules[1].declarations[0].value, "blue");
    }
    auto declarations = css::parseDeclarations("color: red; background: url('a;b.png'); bad; : x; width:");
    expectEqual("declarations", declarations.size(), 2u);
    if (declarations.size() == 2)
        expectEqual("semicolon in string", declarations[1].value, "url('a;b.png')");

    // --- Selector parsing and specificity ---
    expectEqual("id", specificity("#x"), 1u << 20);
    expectEqual("two classes", specificity(".a.b"), 2u << 10);
    expectEqual("descendant tags", specificity("div p"), 2u);
    expectEqual(":not counts its argument", specificity("a:not(.b)"), (1u << 10) | 1);
    expectEqual("attribute", specificity("input[type=text]"), (1u << 10) | 1);
    expect("invalid: dangling combinator", !css::parseSelector("div >"));
    expect("invalid: double combinator", !css::parseSelector("a > > b"));
    expect("invalid: unknown pseudo", !css::parseSelector("a:nope"));
    expect("valid: hover", css::parseSelector("a:hover").has_value());

    // --- Matching ---
    const char* page = R"(<div id=outer class="box main" data-x="en-US">
        <p id=p class=intro>Hi <span id=span>there</span></p>
        <ul id=list><li id=li1>1<li id=li2>2<li id=li3>3</ul></div>)";
    expect("descendant", selectorMatches(page, "div p span", "span"));
    expect("child", selectorMatches(page, "div > p", "p"));
    expect("child fails for grandchild", !selectorMatches(page, "div > span", "span"));
    expect("compound classes", selectorMatches(page, ".box.main", "outer"));
    expect("id + class", selectorMatches(page, "#outer .intro", "p"));
    expect("first-child", selectorMatches(page, "li:first-child", "li1"));
    expect("first-child fails", !selectorMatches(page, "li:first-child", "li2"));
    expect("last-child", selectorMatches(page, "li:last-child", "li3"));
    expect("next sibling", selectorMatches(page, "li + li", "li2"));
    expect("next sibling fails", !selectorMatches(page, "#li1 + li", "li3"));
    expect("subsequent sibling", selectorMatches(page, "#li1 ~ li", "li3"));
    expect("p ~ ul", selectorMatches(page, "p ~ ul", "list"));
    expect("[class~=main]", selectorMatches(page, "[class~=main]", "outer"));
    expect("[class^=bo]", selectorMatches(page, "[class^=bo]", "outer"));
    expect("[data-x|=en]", selectorMatches(page, "[data-x|=en]", "outer"));
    expect("[data-x*=\"-U\"]", selectorMatches(page, "[data-x*=\"-U\"]", "outer"));
    expect(":not", selectorMatches(page, "p:not(div)", "p"));
    expect(":not fails", !selectorMatches(page, "p:not(.intro)", "p"));
    expect("universal", selectorMatches(page, "* > *", "span"));
    expect("hover never matches", !selectorMatches(page, "p:hover", "p"));

    // --- Cascade ---
    std::string plain = "<p id=p class=intro>text <span id=s>inner</span></p>";
    expectEqual("class beats tag", styleOf(plain, "p{color:red} .intro{color:green} p{color:blue}", "p", "color"), "green");
    expectEqual("later wins at equal specificity", styleOf(plain, "p{color:red} p{color:blue}", "p", "color"), "blue");
    expectEqual("important beats specificity", styleOf(plain, "p{color:red !important} #p{color:green}", "p", "color"), "red");
    std::string inlined = "<p id=p class=intro style=\"color: purple\">x</p>";
    expectEqual("inline beats id", styleOf(inlined, "#p{color:green}", "p", "color"), "purple");
    expectEqual("important beats inline", styleOf(inlined, "p{color:green !important}", "p", "color"), "green");
    expectEqual("author beats UA", styleOf(plain, "p{margin-top:5px}", "p", "margin-top"), "5px");
    expectEqual("UA default", styleOf(plain, "", "p", "margin-top"), "1em");

    // --- Inheritance ---
    expectEqual("color inherits", styleOf(plain, "p{color:red}", "s", "color"), "red");
    expectEqual("margin doesn't inherit", styleOf(plain, "p{margin-left:9px}", "s", "margin-left"), "<unset>");
    expectEqual("inherit keyword", styleOf(plain, "p{margin-top:5px} span{margin-top:inherit}", "s", "margin-top"), "5px");
    expectEqual("initial keyword", styleOf(plain, "p{color:red} span{color:initial}", "s", "color"), "<unset>");

    // --- Font size ---
    std::string nested = "<div id=d><p id=p>a<span id=s>b</span></p></div>";
    expectEqual("default font size", styleOf(nested, "", "d", "font-size"), "16px");
    expectEqual("em", styleOf(nested, "div{font-size:20px} p{font-size:2em}", "p", "font-size"), "40px");
    expectEqual("percent", styleOf(nested, "div{font-size:20px} p{font-size:2em} span{font-size:50%}", "s", "font-size"), "20px");
    expectEqual("em doesn't compound", styleOf(nested, "p{font-size:2em}", "s", "font-size"), "32px");
    expectEqual("keyword", styleOf(nested, "p{font-size:x-large}", "p", "font-size"), "24px");
    expectEqual("h1 is 2em", styleOf("<h1 id=h>x</h1>", "", "h", "font-size"), "32px");

    // --- Shorthands ---
    expectEqual("margin 2 values: top", styleOf(plain, "p{margin:1px 2px}", "p", "margin-top"), "1px");
    expectEqual("margin 2 values: left", styleOf(plain, "p{margin:1px 2px}", "p", "margin-left"), "2px");
    expectEqual("padding 4 values", styleOf(plain, "p{padding:1px 2px 3px 4px}", "p", "padding-left"), "4px");
    expectEqual("longhand after shorthand", styleOf(plain, "p{margin:1px; margin-top:7px}", "p", "margin-top"), "7px");
    expectEqual("border width", styleOf(plain, "p{border:2px solid red}", "p", "border-left-width"), "2px");
    expectEqual("border color", styleOf(plain, "p{border:2px solid red}", "p", "border-top-color"), "red");
    expectEqual("background color", styleOf(plain, "p{background:#fff url(x.png) no-repeat}", "p", "background-color"), "#fff");

    // --- Variables, media, display ---
    expectEqual("var()", styleOf(plain, ":root{--main: red} p{color: var(--main)}", "p", "color"), "red");
    expectEqual("var() fallback", styleOf(plain, "p{color: var(--nope, blue)}", "p", "color"), "blue");
    expectEqual("var() inherited", styleOf(plain, ":root{--main: red} span{color: var(--main)}", "s", "color"), "red");
    expectEqual("var() overridden in subtree", styleOf(plain, ":root{--c: red} p{--c: blue} span{color: var(--c)}", "s", "color"), "blue");
    expectEqual("var() names are case-sensitive", styleOf(plain, ":root{--mainColor: red; --maincolor: blue} p{color: var(--mainColor)}", "p", "color"), "red");
    expectEqual("var() chain", styleOf(plain, ":root{--a: var(--b); --b: green} p{color: var(--a)}", "p", "color"), "green");
    expectEqual("font shorthand size", styleOf(plain, "p{font: italic bold 12px/1.5 Georgia, serif}", "p", "font-size"), "12px");
    expectEqual("font shorthand family", styleOf(plain, "p{font: italic bold 12px/1.5 Georgia, serif}", "p", "font-family"), "Georgia, serif");
    expectEqual("font shorthand line-height", styleOf(plain, "p{font: 12px / 2 serif}", "p", "line-height"), "2");
    expectEqual("font shorthand weight", styleOf(plain, "p{font: 600 1em sans-serif}", "p", "font-weight"), "600");
    expectEqual("var() in a list", styleOf(plain, ":root{--w:3px} p{margin:var(--w) 0}", "p", "margin-top"), "3px");
    expectEqual("media too wide skipped", styleOf(plain, "@media (min-width: 2000px){p{color:red}}", "p", "color"), "black");
    expectEqual("range media: width >=", styleOf(plain, "@media (width >= 1012px){p{color:red}}", "p", "color"), "red");
    expectEqual("range media: width <=", styleOf(plain, "@media (width <= 1011.98px){p{color:red}}", "p", "color"), "black");
    expectEqual("range media: between", styleOf(plain, "@media (1000px < width <= 1300px){p{color:red}}", "p", "color"), "red");
    expectEqual("range media: reversed", styleOf(plain, "@media (2000px <= width){p{color:red}}", "p", "color"), "black");
    expectEqual("media: calc() in a query", styleOf(plain, "@media all and (max-width:calc(640px - 1px)){p{color:red}}", "p", "color"), "black");
    expectEqual("media: calc() that matches", styleOf(plain, "@media (min-width:calc(100px + 1em)){p{color:red}}", "p", "color"), "red");
    expectEqual("media: unreadable size doesn't match", styleOf(plain, "@media (max-width: foo){p{color:red}}", "p", "color"), "black");
    expectEqual("media: em units", styleOf(plain, "@media (min-width: 64em){p{color:red}}", "p", "color"), "red");
    expectEqual("media: not", styleOf(plain, "@media not all and (max-width: 600px){p{color:red}}", "p", "color"), "red");
    expectEqual("media: dark scheme skipped", styleOf(plain, "@media (prefers-color-scheme: dark){p{color:red}}", "p", "color"), "black");
    expectEqual("media: touch-only skipped", styleOf(plain, "@media (hover: none) and (pointer: coarse){p{color:red}}", "p", "color"), "black");
    expectEqual("media: list, one matches", styleOf(plain, "@media print, (min-width: 100px){p{color:red}}", "p", "color"), "red");
    const char* fade = "@keyframes fadeIn { from { opacity: 0 } 50% { opacity: .5 } to { opacity: 1; color: red } }";
    expectEqual("animation forwards shows the end state",
                styleOf(plain, std::string(fade) + " p { opacity: 0; animation: fadeIn 1s ease-out forwards }", "p", "opacity"), "1");
    expectEqual("final keyframe sets other properties",
                styleOf(plain, std::string(fade) + " p { animation: 1s both fadeIn }", "p", "color"), "red");
    expectEqual("no fill mode: base style stays",
                styleOf(plain, std::string(fade) + " p { opacity: 0.3; animation: fadeIn 1s }", "p", "opacity"), "0.3");
    expectEqual("infinite animations aren't frozen",
                styleOf(plain, std::string(fade) + " p { opacity: 0.3; animation: fadeIn 1s infinite forwards }", "p", "opacity"), "0.3");
    expectEqual("longhand animation-name",
                styleOf(plain, std::string(fade) + " p { opacity: 0; animation-name: fadeIn; animation-fill-mode: forwards }", "p", "opacity"), "1");
    expectEqual("reduced motion applies", styleOf(plain, "@media (prefers-reduced-motion: reduce){p{color:red}}", "p", "color"), "red");
    expectEqual("no-preference skipped", styleOf(plain, "@media (prefers-reduced-motion: no-preference){p{color:red}}", "p", "color"), "black");
    expectEqual("bgcolor hint", styleOf("<table><tr><td id=c bgcolor=red>x</td></tr></table>", "", "c", "background-color"), "red");
    expectEqual("CSS beats hints", styleOf("<table><tr><td id=c bgcolor=red>x</td></tr></table>", "td{background-color:blue}", "c", "background-color"), "blue");
    expectEqual("width hint", styleOf("<table id=t width='85%'></table>", "", "t", "width"), "85%");
    expectEqual("font color hint", styleOf("<font id=f color=green>x</font>", "", "f", "color"), "green");
    expectEqual("display none hides", styleOf(plain, "span{display:none}", "s", "color"), "<not rendered>");
    expectEqual("head hidden", styleOf("<title id=t>x</title>", "", "t", "display"), "<not rendered>");
    expectEqual("div is block", styleOf("<div id=d></div>", "", "d", "display"), "block");
    expectEqual("link color", styleOf("<a id=a href=x>l</a>", "", "a", "color"), "#0000ee");
    expectEqual("a without href", styleOf("<a id=a>l</a>", "", "a", "color"), "black");

    // --- Lengths and math functions ---
    css::LengthContext lc;
    lc.fontSize = 20;
    lc.percentBase = 200;
    lc.viewportWidth = 1000;
    lc.viewportHeight = 500;
    auto length = [&](std::string_view v) {
        auto r = css::resolveLength(v, lc);
        return r ? std::to_string(static_cast<int>(*r * 100 + (*r >= 0 ? 0.5f : -0.5f)) / 100.0).substr(0, 6) : "<none>";
    };
    expectEqual("px", length("12px"), "12.000");
    expectEqual("em", length("1.5em"), "30.000");
    expectEqual("rem", length("2rem"), "32.000");
    expectEqual("percent", length("25%"), "50.000");
    expectEqual("vw", length("10vw"), "100.00");
    expectEqual("zero", length("0"), "0.0000");
    expectEqual("bare number isn't a length", length("12"), "<none>");
    expectEqual("auto", length("auto"), "<none>");
    expectEqual("calc add", length("calc(100% - 20px)"), "180.00");
    expectEqual("calc precedence", length("calc(10px + 2 * 5px)"), "20.000");
    expectEqual("calc parens", length("calc((10px + 2px) * 2)"), "24.000");
    expectEqual("calc divide", length("calc(100% / 3)"), "66.670");
    expectEqual("calc nested", length("calc(1em + calc(50% - 10px))"), "110.00");
    expectEqual("min", length("min(100%, 150px)"), "150.00");
    expectEqual("max", length("max(4px, .25rem)"), "4.0000");
    expectEqual("clamp middle", length("clamp(1rem, 2vw, 40px)"), "20.000");
    expectEqual("clamp low", length("clamp(30px, 1vw, 40px)"), "30.000");
    expectEqual("clamp high", length("clamp(1px, 10vw, 40px)"), "40.000");
    expectEqual("negative", length("calc(-1 * 8px)"), "-8.000");
    expectEqual("uppercase units", length("CALC(10PX + 1EM)"), "30.000");
    expectEqual("px * px rejected", length("calc(2px * 3px)"), "<none>");
    expectEqual("divide by zero rejected", length("calc(10px / 0)"), "<none>");
    expectEqual("unbalanced rejected", length("calc(10px + 2px"), "<none>");
    css::LengthContext noBase;
    expectEqual("percent without base", css::resolveLength("calc(50% + 1px)", noBase).has_value(), false);
    expectEqual("font-size clamp", styleOf(plain, "p{font-size: clamp(10px, 1px + 1em, 30px)}", "p", "font-size"), "17px");

    // --- ::before / ::after ---
    std::string para2 = "<p id=p class=x title='T!'>text</p>";
    expectEqual("::before text", generated(para2, "p::before{content:'Hi ';color:red}", "p", "before"), "Hi |red");
    expectEqual("::after text", generated(para2, "p::after{content:\"!\"}", "p", "after"), "!|black");
    expectEqual("old :before syntax", generated(para2, "p:before{content:'>'}", "p", "before"), ">|black");
    expectEqual("attr()", generated(para2, "p::after{content:' (' attr(title) ')'}", "p", "after"), " (T!)|black");
    expectEqual("hex escape eats one space", generated(para2, "p::before{content:'\\2192 x'}", "p", "before"), "\xE2\x86\x92x|black");
    expectEqual("escaped space stays", generated(para2, "p::before{content:'\\2192\\ x'}", "p", "before"), "\xE2\x86\x92 x|black");
    expectEqual("quotes", generated(para2, "p::before{content:open-quote}", "p", "before"), "\xE2\x80\x9C|black");
    expectEqual("empty content still makes a box",
                generated(para2, "p::before{content:'';display:block;width:10px}", "p", "before", "width"), "|10px");
    expectEqual("content: none makes no box", generated(para2, "p::before{content:none;color:red}", "p", "before"), "<none>");
    expectEqual("no content: no box", generated(para2, "p::before{color:red}", "p", "before"), "<none>");
    expectEqual("only where the selector matches", generated(para2, ".y::before{content:'a'}", "p", "before"), "<none>");
    expectEqual("inherits from its element", generated(para2, "p{color:green} p::before{content:'a'}", "p", "before"), "a|green");
    expectEqual("more specific rule wins",
                generated(para2, ".x::before{content:'a';color:red} p::before{content:'b';color:blue}", "p", "before"), "a|red");
    expectEqual("the element itself is unaffected", styleOf(para2, "p::before{content:'a';color:red}", "p", "color"), "black");
    expect("::before must be last", !css::parseSelector("p::before span").has_value() || generated("<p id=q><span>x</span></p>", "p::before span{content:'z'}", "q", "before") == "<none>");
    expectEqual("no ::before on images", generated("<img id=i>", "img::before{content:'x'}", "i", "before"), "<none>");

    // --- @font-face ---
    {
        auto sheet = css::parseStylesheet(
            "@font-face { font-family: 'Fira Sans'; font-weight: 300 800; font-style: italic;"
            " src: url(a.eot) format('embedded-opentype'), url(a.woff2) format('woff2'), url(a.woff) format('woff'), local(Fira) }"
            "@font-face { font-family: X; src: url(x.ttf); unicode-range: U+0400-045F }"
            "@font-face { font-family: Y; src: url(y.ttf); unicode-range: U+00??, U+0131 }"
            "p { color: red }");
        expectEqual("font faces", sheet.fontFaces.size(), size_t { 3 });
        expectEqual("rules still parse", sheet.rules.size(), size_t { 1 });
        const auto& fira = sheet.fontFaces[0];
        expectEqual("family", fira.family, "Fira Sans");
        expectEqual("sources skip EOT and local()", fira.sources.size(), size_t { 2 });
        expectEqual("first source", fira.sources[0], "a.woff2");
        expect("weight range and style", fira.minWeight == 300 && fira.maxWeight == 800 && fira.italic);
        expect("cyrillic-only face doesn't cover Latin", !sheet.fontFaces[1].coversLatin);
        expect("U+00?? covers Latin", sheet.fontFaces[2].coversLatin);
        css::rewriteUrls(sheet, [](std::string_view u) { return "https://x.example/" + std::string(u); });
        expectEqual("font URLs are rewritten", sheet.fontFaces[0].sources[0], "https://x.example/a.woff2");
    }

    return test::summary("css");
}
