// Vireo: a lightweight, fast, hackable web browser.
//
// For now this is a command-line driver for the Talon engine: it loads a
// page (from the web or from disk), parses it and prints the DOM tree.

#include <chrono>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <string>

#include "talon/dom/Node.h"
#include "talon/html/Parser.h"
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

} // namespace

int main(int argc, char** argv)
{
    bool showHeaders = false;
    bool showSource = false;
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

    if (!quiet)
        talon::dom::dumpTree(*document, std::cout);

    if (showTime) {
        std::cerr << "loaded " << response.body.size() << " bytes (" << encoding << ") in " << loadMs << " ms, "
                  << "parsed in " << parseMs << " ms\n";
    }
    return 0;
}
