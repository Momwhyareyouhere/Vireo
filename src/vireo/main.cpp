// Vireo: a lightweight, fast, hackable web browser.
//
// For now this is a command-line driver for the Talon engine: it parses an
// HTML file and prints the resulting DOM tree.

#include <chrono>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>
#include <string>

#include "talon/dom/Node.h"
#include "talon/html/Parser.h"

namespace {

constexpr const char* kVersion = "0.1.0";

void printUsage(std::ostream& out)
{
    out << "Usage: vireo [options] <file.html | ->\n"
           "\n"
           "Parses an HTML file with the Talon engine and prints its DOM tree.\n"
           "Use '-' to read from standard input.\n"
           "\n"
           "Options:\n"
           "  --time       print how long parsing took (to stderr)\n"
           "  --quiet      don't print the tree (useful with --time)\n"
           "  --version    print the version and exit\n"
           "  -h, --help   print this help and exit\n";
}

bool readSource(const std::string& path, std::string& out)
{
    if (path == "-") {
        out.assign(std::istreambuf_iterator<char>(std::cin), std::istreambuf_iterator<char>());
        return true;
    }
    std::ifstream file(path, std::ios::binary);
    if (!file)
        return false;
    std::ostringstream buffer;
    buffer << file.rdbuf();
    out = std::move(buffer).str();
    return true;
}

} // namespace

int main(int argc, char** argv)
{
    bool showTime = false;
    bool quiet = false;
    std::string path;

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
        if (arg == "--time") {
            showTime = true;
        } else if (arg == "--quiet") {
            quiet = true;
        } else if (arg.size() > 1 && arg[0] == '-' && arg != "-") {
            std::cerr << "vireo: unknown option '" << arg << "'\n";
            printUsage(std::cerr);
            return 2;
        } else {
            path = arg;
        }
    }

    if (path.empty()) {
        printUsage(std::cerr);
        return 2;
    }

    std::string source;
    if (!readSource(path, source)) {
        std::cerr << "vireo: cannot read '" << path << "'\n";
        return 1;
    }

    auto start = std::chrono::steady_clock::now();
    auto document = talon::html::Parser(source).parse();
    auto elapsed = std::chrono::steady_clock::now() - start;

    if (!quiet)
        talon::dom::dumpTree(*document, std::cout);

    if (showTime) {
        double ms = std::chrono::duration<double, std::milli>(elapsed).count();
        std::cerr << "parsed " << source.size() << " bytes in " << ms << " ms\n";
    }
    return 0;
}
