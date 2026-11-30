// Parser tests: each case parses some HTML and compares a compact
// serialization of the resulting tree with what browsers produce.

#include <iostream>
#include <string>
#include <string_view>

#include "talon/dom/Node.h"
#include "talon/html/Parser.h"

namespace {

using namespace talon;

void serialize(const dom::Node& node, std::string& out)
{
    switch (node.type()) {
    case dom::NodeType::Document:
        break;
    case dom::NodeType::DocumentType:
        out += "<!DOCTYPE " + static_cast<const dom::DocumentType&>(node).name() + ">";
        return;
    case dom::NodeType::Text:
        out += static_cast<const dom::Text&>(node).data();
        return;
    case dom::NodeType::Comment:
        out += "<!--" + static_cast<const dom::Comment&>(node).data() + "-->";
        return;
    case dom::NodeType::Element: {
        const auto& element = static_cast<const dom::Element&>(node);
        out += "<" + element.tagName();
        for (const auto& attribute : element.attributes())
            out += " " + attribute.name + "=\"" + attribute.value + "\"";
        out += ">";
        break;
    }
    }

    for (const auto& child : node.children())
        serialize(*child, out);

    if (node.isElement()) {
        const auto& element = static_cast<const dom::Element&>(node);
        if (!html::isVoidElement(element.tagName()))
            out += "</" + element.tagName() + ">";
    }
}

std::string parseAndSerialize(std::string_view html)
{
    auto document = html::Parser(html).parse();
    std::string out;
    serialize(*document, out);
    return out;
}

// Wraps body content in the <html><head></head><body> boilerplate.
std::string body(std::string_view content)
{
    return "<html><head></head><body>" + std::string(content) + "</body></html>";
}

int failures = 0;
int total = 0;

void check(std::string_view name, std::string_view input, const std::string& expected)
{
    ++total;
    std::string actual = parseAndSerialize(input);
    if (actual == expected)
        return;
    ++failures;
    std::cerr << "FAIL: " << name << "\n"
              << "  input:    " << input << "\n"
              << "  expected: " << expected << "\n"
              << "  actual:   " << actual << "\n";
}

} // namespace

int main()
{
    check("empty document", "", body(""));
    check("implied structure", "hello", body("hello"));
    check("doctype and title",
          "<!DOCTYPE html><title>T &amp; U</title><p>x",
          "<!DOCTYPE html><html><head><title>T & U</title></head><body><p>x</p></body></html>");
    check("unclosed paragraphs", "<p>a<p>b", body("<p>a</p><p>b</p>"));
    check("block closes paragraph", "<p>a<div>b</div>", body("<p>a</p><div>b</div>"));
    check("unclosed list items", "<ul><li>1<li>2</ul>", body("<ul><li>1</li><li>2</li></ul>"));
    check("nested lists", "<ul><li>a<ul><li>b</ul><li>c</ul>",
          body("<ul><li>a<ul><li>b</li></ul></li><li>c</li></ul>"));
    check("end tag closes inner p", "<div><p>text</div>after", body("<div><p>text</p></div>after"));
    check("stray end tag ignored", "<span>a</div>b</span>", body("<span>ab</span>"));
    check("stray </p>", "a</p>b", body("a<p></p>b"));
    check("void elements", "<img src=a.png alt='x y'><br/>text",
          body("<img src=\"a.png\" alt=\"x y\"><br>text"));
    check("attributes: case, duplicates, no value",
          "<INPUT Type=checkbox CHECKED type=radio>",
          body("<input type=\"checkbox\" checked=\"\">"));
    check("character references", "&lt;&#65;&#x42;&copy &nbsp;&bogus;",
          body("<AB\xC2\xA9 \xC2\xA0&bogus;"));
    check("ampersand in attribute URL", "<a href=\"?a=1&copy=2&amp;b=3\">x</a>",
          body("<a href=\"?a=1&copy=2&b=3\">x</a>"));
    check("script is raw text", "<script>if (a<b) x='</p>';</script>",
          "<html><head><script>if (a<b) x='</p>';</script></head><body></body></html>");
    check("style is raw text", "<style>p > a { color: red }</style><p>x",
          "<html><head><style>p > a { color: red }</style></head><body><p>x</p></body></html>");
    check("comments", "<!-- hi --><p>a<!--b-->c",
          "<!-- hi --><html><head></head><body><p>a<!--b-->c</p></body></html>");
    check("pre drops first newline", "<pre>\nline</pre>", body("<pre>line</pre>"));
    check("headings don't nest", "<h1>a<h2>b", body("<h1>a</h1><h2>b</h2>"));
    check("table cells", "<table><tr><td>a<td>b<tr><td>c</table>",
          body("<table><tr><td>a</td><td>b</td></tr><tr><td>c</td></tr></table>"));
    check("link after head goes into head", "<head></head><link rel=x><p>y",
          "<html><head><link rel=\"x\"></head><body><p>y</p></body></html>");
    check("whitespace before body", "<html> <head> <title>t</title> </head> <body>x",
          "<html><head> <title>t</title> </head> <body>x</body></html>");
    check("lone less-than", "a < b", body("a < b"));
    check("unterminated tag dropped", "text<div class=", body("text"));

    if (failures == 0) {
        std::cout << "all " << total << " tests passed\n";
        return 0;
    }
    std::cerr << failures << " of " << total << " tests failed\n";
    return 1;
}
