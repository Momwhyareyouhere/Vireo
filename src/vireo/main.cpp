// Vireo: a lightweight, fast, hackable web browser.
//
// For now this is a command-line driver for the Talon engine: it loads a
// page (from the web or from disk), parses it and prints the DOM tree.

#include <chrono>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <string>

#include "talon/css/StyleResolver.h"
#include "talon/dom/Node.h"
#include "talon/html/Parser.h"
#include "talon/layout/Layout.h"
#include "talon/net/Loader.h"
#include "talon/net/URL.h"
#include "talon/text/Encoding.h"

namespace {

constexpr const char* kVersion = "0.1.0";

using Clock = std::chrono::steady_clock;

double millisecondsSince(Clock::time_point start)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

void printUsage(std::ostream& out)
{
    out << "Usage: vireo [options] <url | file | ->\n"
           "\n"
           "Loads a page with the Talon engine and prints its DOM tree.\n"
           "Examples: vireo example.com\n"
           "          vireo https://example.com/page.html\n"
           "          vireo ./page.html\n"
           "          cat page.html | vireo -\n"
           "\n"
           "Options:\n"
           "  --headers    print the response status and headers (to stderr)\n"
           "  --source     print the page source instead of the DOM tree\n"
           "  --style      print the styled tree (computed CSS) instead of the DOM tree\n"
           "  --layout     print the layout tree (box positions and lines)\n"
           "  --width=N    viewport width for layout (default 1280)\n"
           "  --time       print load and parse times (to stderr)\n"
           "  --quiet      don't print the page\n"
           "  --version    print the version and exit\n"
           "  -h, --help   print this help and exit\n";
}

// Turns what a user typed into a URL: "example.com" -> https://example.com/,
// "./page.html" -> file:///full/path/page.html.
std::optional<talon::net::URL> urlFromUserInput(const std::string& input)
{
    if (input.find("://") != std::string::npos)
        return talon::net::URL::parse(input);

    std::error_code error;
    if (std::filesystem::exists(input, error)) {
        auto path = std::filesystem::absolute(input, error).lexically_normal();
        return talon::net::URL::parse("file://" + path.string());
    }
    return talon::net::URL::parse("https://" + input);
}

std::string textContent(const talon::dom::Node& node)
{
    std::string text;
    for (const auto& child : node.children()) {
        if (child->isText())
            text += static_cast<const talon::dom::Text&>(*child).data();
    }
    return text;
}

// Adds the page's <style> blocks and <link rel=stylesheet> files, in order.
void collectStylesheets(const talon::dom::Node& node, const talon::net::URL& base, talon::css::StyleResolver& resolver)
{
    if (node.isElement()) {
        const auto& element = static_cast<const talon::dom::Element&>(node);
        if (element.tagName() == "style") {
            resolver.addStylesheet(talon::css::parseStylesheet(textContent(element)));
        } else if (element.tagName() == "link") {
            const std::string* rel = element.getAttribute("rel");
            const std::string* href = element.getAttribute("href");
            const std::string* media = element.getAttribute("media");
            bool isStylesheet = rel && rel->find("stylesheet") != std::string::npos && rel->find("alternate") == std::string::npos;
            bool isPrint = media && media->find("print") != std::string::npos && media->find("screen") == std::string::npos;
            if (isStylesheet && href && !isPrint) {
                auto url = talon::net::URL::parse(*href, &base);
                auto css = url ? talon::net::load(*url) : std::unexpected(std::string("invalid URL"));
                if (css && css->status < 400) {
                    std::string encoding = talon::text::normalizeEncodingLabel(css->charset());
                    resolver.addStylesheet(talon::css::parseStylesheet(talon::text::decodeToUtf8(css->body, encoding.empty() ? "utf-8" : encoding)));
                } else {
                    std::cerr << "vireo: stylesheet " << *href << ": " << (css ? css->reason : css.error()) << "\n";
                }
            }
        }
    }
    for (const auto& child : node.children())
        collectStylesheets(*child, base, resolver);
}

} // namespace

int main(int argc, char** argv)
{
    bool showHeaders = false;
    bool showSource = false;
    bool showStyle = false;
    bool showLayout = false;
    float viewportWidth = 1280;
    bool showTime = false;
    bool quiet = false;
    std::string target;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            printUsage(std::cout);
            return 0;
        }
        if (arg == "--version") {
            std::cout << "Vireo " << kVersion << " (Talon engine)\n";
            return 0;
        }
        if (arg == "--headers") {
            showHeaders = true;
        } else if (arg == "--source") {
            showSource = true;
        } else if (arg == "--layout") {
            showLayout = true;
        } else if (arg.starts_with("--width=")) {
            viewportWidth = std::stof(arg.substr(8));
        } else if (arg == "--style") {
            showStyle = true;
        } else if (arg == "--time") {
            showTime = true;
        } else if (arg == "--quiet") {
            quiet = true;
        } else if (arg.size() > 1 && arg[0] == '-') {
            std::cerr << "vireo: unknown option '" << arg << "'\n";
            printUsage(std::cerr);
            return 2;
        } else {
            target = arg;
        }
    }

    if (target.empty()) {
        printUsage(std::cerr);
        return 2;
    }

    // 1. Load
    auto loadStart = Clock::now();
    talon::net::Response response;
    if (target == "-") {
        response.status = 200;
        response.headers.add("Content-Type", "text/html");
        response.body.assign(std::istreambuf_iterator<char>(std::cin), std::istreambuf_iterator<char>());
    } else {
        auto url = urlFromUserInput(target);
        if (!url) {
            std::cerr << "vireo: invalid URL '" << target << "'\n";
            return 1;
        }
        auto loaded = talon::net::load(*url);
        if (!loaded) {
            std::cerr << "vireo: " << loaded.error() << "\n";
            return 1;
        }
        response = std::move(*loaded);
    }
    double loadMs = millisecondsSince(loadStart);

    if (showHeaders) {
        std::cerr << response.url.serialize() << "\n" << response.status << " " << response.reason << "\n";
        for (const auto& header : response.headers.all())
            std::cerr << header.name << ": " << header.value << "\n";
        std::cerr << "\n";
    }
    if (response.status >= 400)
        std::cerr << "vireo: server returned " << response.status << " " << response.reason << "\n";

    // 2. Decode to UTF-8
    std::string mimeType = response.mimeType();
    bool isHtml = mimeType.empty() || mimeType == "text/html" || mimeType == "application/xhtml+xml";
    std::string encoding = talon::text::detectHtmlEncoding(response.body, response.charset());
    std::string source = talon::text::decodeToUtf8(response.body, encoding);

    if (showSource || !isHtml) {
        if (!isHtml && !showSource)
            std::cerr << "vireo: not an HTML page (" << mimeType << "), showing source\n";
        if (!quiet)
            std::cout << source;
        return 0;
    }

    // 3. Parse
    auto parseStart = Clock::now();
    auto document = talon::html::Parser(source).parse();
    double parseMs = millisecondsSince(parseStart);

    // 4. Style
    double cssLoadMs = 0, styleMs = 0;
    std::unique_ptr<talon::css::StyledNode> styled;
    if (showStyle || showLayout) {
        auto cssStart = Clock::now();
        talon::css::StyleResolver resolver;
        collectStylesheets(*document, response.url, resolver);
        cssLoadMs = millisecondsSince(cssStart);
        auto styleStart = Clock::now();
        styled = resolver.resolve(*document);
        styleMs = millisecondsSince(styleStart);
    }

    // 5. Layout
    double layoutMs = 0;
    std::unique_ptr<talon::layout::LayoutBox> layoutTree;
    if (showLayout && styled) {
        auto fonts = talon::layout::createSystemFontProvider();
        auto layoutStart = Clock::now();
        talon::layout::Viewport viewport;
        viewport.width = viewportWidth;
        layoutTree = talon::layout::layoutDocument(*styled, viewport, *fonts);
        layoutMs = millisecondsSince(layoutStart);
        if (!quiet)
            talon::layout::dumpLayoutTree(*layoutTree, std::cout);
    }

    if (!quiet && !showLayout) {
        if (showStyle && styled)
            talon::css::dumpStyledTree(*styled, std::cout);
        else if (!showStyle)
            talon::dom::dumpTree(*document, std::cout);
    }

    if (showTime) {
        std::cerr << "loaded " << response.body.size() << " bytes (" << encoding << ") in " << loadMs << " ms, "
                  << "parsed in " << parseMs << " ms";
        if (showStyle || showLayout)
            std::cerr << ", stylesheets in " << cssLoadMs << " ms, styled in " << styleMs << " ms";
        if (showLayout)
            std::cerr << ", laid out in " << layoutMs << " ms";
        std::cerr << "\n";
    }
    return 0;
}
