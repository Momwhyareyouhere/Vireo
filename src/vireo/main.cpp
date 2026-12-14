#include <sstream>
#include <fstream>
// Vireo: a lightweight, fast, hackable web browser.
//
//   vireo [url]                      open the browser window
//   vireo --screenshot=out.png url   render a page to a PNG, no window
//   vireo --layout url               print engine internals (see --help)

#include <iostream>
#include <vector>
#include <thread>
#include <chrono>
#include <iterator>
#include <string>

#include "BrowserWindow.h"
#include "UrlInput.h"
#include "talon/Page.h"
#include "talon/script/Engine.h"
#include "talon/dom/Node.h"

namespace {

constexpr const char* kVersion = "0.1.0";

void printUsage(std::ostream& out)
{
    out << "Usage: vireo [options] [url | file | -]...\n"
           "\n"
           "Opens a browser window (one tab per URL), or with an output option, prints\n"
           "what the Talon engine made of the page. '-' reads HTML from standard input.\n"
           "Settings: ~/.config/vireo/config\n"
           "\n"
           "Output options:\n"
           "  --screenshot=FILE  render the page to a PNG file (no window)\n"
           "  --dom              print the DOM tree\n"
           "  --source           print the decoded page source\n"
           "  --style            print the styled tree (computed CSS)\n"
           "  --layout           print the layout tree (box positions and lines)\n"
           "  --js=FILE          run a JavaScript file (console output to stdout); - for stdin\n"
           "  --no-js            don't run page scripts\n"
           "\n"
           "Other options:\n"
           "  --width=N          viewport width (default 1280)\n"
           "  --height=N         viewport height (default 800)\n"
           "  --full             with --screenshot: capture the whole page\n"
           "  --scroll=N         with --screenshot: start N pixels down the page\n"
           "  --headers          print the response status and headers (stderr)\n"
           "  --time             print timings for each step (stderr)\n"
           "  --wait=MS          let the page's timers and requests run for MS\n"
           "                     milliseconds before the output\n"
           "  --eval=CODE        run JavaScript in the page (after --wait), print\n"
           "                     the result\n"
           "  --version          print the version and exit\n"
           "  -h, --help         print this help and exit\n";
}

// vireo --js=FILE: runs a script in Talon's JavaScript engine.
int runScript(const std::string& path)
{
    std::string source;
    if (path == "-") {
        std::stringstream in;
        in << std::cin.rdbuf();
        source = in.str();
    } else {
        std::ifstream file(path);
        if (!file) {
            std::cerr << "vireo: cannot read " << path << "\n";
            return 1;
        }
        std::stringstream in;
        in << file.rdbuf();
        source = in.str();
    }
    talon::script::Engine engine;
    engine.timeLimit = std::chrono::milliseconds(0); // a script run from the command line may take its time
    engine.console = [](std::string_view level, std::string_view text) {
        (level == "error" || level == "warn" ? std::cerr : std::cout) << text << "\n";
    };
    engine.beginTask();
    auto result = engine.evaluate(source, path == "-" ? "stdin" : path);
    if (!result) {
        std::cerr << result.error() << "\n";
        return 1;
    }
    return 0;
}

} // namespace

int main(int argc, char** argv)
{
    enum class Output { Window, Screenshot, Dom, Source, Style, Layout };
    Output output = Output::Window;
    std::string screenshotPath;
    float width = 1280, height = 800, scroll = 0;
    bool fullPage = false, showHeaders = false, showTime = false;
    int waitMs = 0;
    std::vector<std::string> evalCode;
    std::string target;
    std::vector<std::string> targets;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        try {
            if (arg.starts_with("--js=")) {
                return runScript(arg.substr(5));
            }
            if (arg == "--no-js") {
                talon::Page::setScriptingEnabled(false);
                continue;
            }
            if (arg == "-h" || arg == "--help") {
                printUsage(std::cout);
                return 0;
            } else if (arg == "--version") {
                std::cout << "Vireo " << kVersion << " (Talon engine)\n";
                return 0;
            } else if (arg.starts_with("--screenshot=")) {
                output = Output::Screenshot;
                screenshotPath = arg.substr(13);
            } else if (arg == "--dom") {
                output = Output::Dom;
            } else if (arg == "--source") {
                output = Output::Source;
            } else if (arg == "--style") {
                output = Output::Style;
            } else if (arg == "--layout") {
                output = Output::Layout;
            } else if (arg.starts_with("--width=")) {
                width = std::stof(arg.substr(8));
            } else if (arg.starts_with("--height=")) {
                height = std::stof(arg.substr(9));
            } else if (arg.starts_with("--scroll=")) {
                scroll = std::stof(arg.substr(9));
            } else if (arg == "--full") {
                fullPage = true;
            } else if (arg == "--headers") {
                showHeaders = true;
            } else if (arg == "--time") {
                showTime = true;
            } else if (arg.starts_with("--eval=")) {
                evalCode.push_back(arg.substr(7));
            } else if (arg.starts_with("--wait=")) {
                waitMs = std::atoi(arg.c_str() + 7);
            } else if (arg.size() > 1 && arg[0] == '-') {
                std::cerr << "vireo: unknown option '" << arg << "'\n";
                printUsage(std::cerr);
                return 2;
            } else {
                target = arg;
                targets.push_back(arg);
            }
        } catch (const std::exception&) {
            std::cerr << "vireo: invalid value in '" << arg << "'\n";
            return 2;
        }
    }

    if (output == Output::Window)
        return vireo::runBrowser(targets);

    if (target.empty()) {
        printUsage(std::cerr);
        return 2;
    }

    auto fonts = talon::layout::createSystemFontProvider();
    talon::layout::Viewport viewport { width, height };
    std::unique_ptr<talon::Page> page;

    if (target == "-") {
        talon::net::Response response;
        response.status = 200;
        response.headers.add("Content-Type", "text/html");
        response.body.assign(std::istreambuf_iterator<char>(std::cin), std::istreambuf_iterator<char>());
        page = talon::Page::fromResponse(std::move(response), *fonts, viewport, talon::Page::Subresources::None);
    } else {
        auto url = vireo::urlFromUserInput(target);
        if (!url) {
            std::cerr << "vireo: invalid URL '" << target << "'\n";
            return 1;
        }
        auto loaded = talon::Page::load(*url, *fonts, viewport);
        if (!loaded) {
            std::cerr << "vireo: " << loaded.error() << "\n";
            return 1;
        }
        page = std::move(*loaded);
    }

    const auto& response = page->response();
    if (showHeaders) {
        std::cerr << response.url.serialize() << "\n" << response.status << " " << response.reason << "\n";
        for (const auto& header : response.headers.all())
            std::cerr << header.name << ": " << header.value << "\n";
        std::cerr << "\n";
    }
    if (response.status >= 400)
        std::cerr << "vireo: server returned " << response.status << " " << response.reason << "\n";

    // --wait: run the page like the window would (timers, requests).
    if (waitMs > 0) {
        auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(waitMs);
        while (std::chrono::steady_clock::now() < until) {
            page->deliverFetches();
            page->runTimers();
            page->afterScripts();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    for (const auto& code : evalCode) {
        auto result = page->evaluateScript(code);
        std::cout << (result ? *result : "error: " + result.error()) << "\n";
        page->afterScripts();
    }

    switch (output) {
    case Output::Source:
        std::cout << page->source();
        break;
    case Output::Dom:
        talon::dom::dumpTree(page->document(), std::cout);
        break;
    case Output::Style:
        if (page->styledRoot())
            talon::css::dumpStyledTree(*page->styledRoot(), std::cout);
        break;
    case Output::Layout:
        if (page->layoutRoot())
            talon::layout::dumpLayoutTree(*page->layoutRoot(), std::cout);
        break;
    case Output::Screenshot: {
        int w = static_cast<int>(width);
        int h = static_cast<int>(fullPage ? std::min(page->contentHeight(), 20000.f) : height);
        talon::gfx::Canvas canvas(w, std::max(1, h));
        canvas.clear(page->displayList().background);
        talon::paint::rasterize(page->displayList(), canvas, 0, fullPage ? 0 : -scroll);
        if (!canvas.writePng(screenshotPath)) {
            std::cerr << "vireo: cannot write " << screenshotPath << "\n";
            return 1;
        }
        break;
    }
    case Output::Window:
        break;
    }

    if (showTime) {
        const auto& t = page->timings();
        std::cerr << "load " << t.load << " ms, parse " << t.parse << " ms, stylesheets " << t.stylesheets
                  << " ms, style " << t.style << " ms, fonts " << t.fonts << " ms (" << t.fontCount << "), images " << t.images << " ms (" << t.imageCount << " decoded), layout " << t.layout << " ms, display list " << t.paint
                  << " ms (" << response.body.size() << " bytes, " << page->encoding() << ")\n";
    }
    return 0;
}
