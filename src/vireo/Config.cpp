#include "Config.h"

#include <charconv>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace vireo {

namespace {

std::string_view trim(std::string_view s)
{
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t'))
        s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r'))
        s.remove_suffix(1);
    return s;
}

std::filesystem::path baseDirectory(const char* xdgVariable, const char* fallback)
{
    if (const char* xdg = std::getenv(xdgVariable); xdg && *xdg)
        return std::filesystem::path(xdg) / "vireo";
    const char* home = std::getenv("HOME");
    return std::filesystem::path(home ? home : ".") / fallback / "vireo";
}

} // namespace

std::string defaultConfigText()
{
    return R"(# Vireo settings. Lines are "key = value"; # starts a comment.

# The page new tabs and the home button open. about:home is Vireo's start page.
homepage = about:home

# Where words typed in the address bar go. %s is replaced by the search.
search = https://html.duckduckgo.com/html/?q=%s

# Colors of Vireo's own toolbar and tabs: light or dark.
theme = light

# Window size when Vireo starts.
window_width = 1280
window_height = 860

# Pixels to scroll per mouse-wheel step or arrow key.
scroll_step = 60

# Reopen the tabs from last time when Vireo starts without a URL.
restore_session = true

# How big Vireo draws everything, for high-DPI screens: auto asks the system,
# or a number such as 1.5 or 2.
scale = auto

# Run the scripts in pages (JavaScript). Turning it off makes pages
# lighter and quieter; some sites need it.
javascript = true

# Remember the pages you visit (~/.local/share/vireo/history); see Ctrl+H.
history = true

# Disk space for the HTTP cache in MB (~/.cache/vireo/http), so pages you
# come back to load faster and use less data. 0 turns it off.
cache_size = 100

# Where downloads go. Empty: your Downloads folder (XDG user dirs).
download_dir =

# Let sites store cookies (needed to stay logged in). Long-lived cookies
# are kept in ~/.local/share/vireo/cookies.
cookies = true
)";
}

Config parseConfig(std::string_view text)
{
    Config config;
    std::istringstream lines { std::string(text) };
    int number = 0;
    for (std::string raw; std::getline(lines, raw);) {
        ++number;
        std::string_view line = raw;
        // A '#' starts a comment, except in the middle of a URL (".../#x").
        if (size_t hash = line.find(" #"); hash != std::string_view::npos)
            line = line.substr(0, hash);
        line = trim(line);
        if (line.empty() || line.starts_with('#'))
            continue;
        size_t equals = line.find('=');
        if (equals == std::string_view::npos) {
            config.warnings.push_back("line " + std::to_string(number) + ": expected key = value");
            continue;
        }
        std::string key(trim(line.substr(0, equals)));
        std::string value(trim(line.substr(equals + 1)));

        auto integer = [&](int& out, int low, int high) {
            int n = 0;
            auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), n);
            if (error != std::errc() || end != value.data() + value.size() || n < low || n > high)
                config.warnings.push_back(key + ": expected a number from " + std::to_string(low) + " to " + std::to_string(high));
            else
                out = n;
        };

        if (key == "homepage") {
            config.homepage = value;
        } else if (key == "search") {
            if (value.find("%s") == std::string::npos)
                config.warnings.push_back("search: needs %s where the search words go");
            else
                config.searchUrl = value;
        } else if (key == "theme") {
            if (value == "light" || value == "dark")
                config.theme = value;
            else
                config.warnings.push_back("theme: expected light or dark");
        } else if (key == "window_width") {
            integer(config.windowWidth, 200, 10000);
        } else if (key == "window_height") {
            integer(config.windowHeight, 150, 10000);
        } else if (key == "scroll_step") {
            int step = static_cast<int>(config.scrollStep);
            integer(step, 1, 2000);
            config.scrollStep = static_cast<float>(step);
        } else if (key == "cache_size") {
            integer(config.cacheMegabytes, 0, 100000);
        } else if (key == "download_dir") {
            config.downloadDir = value;
        } else if (key == "scale") {
            float n = 0;
            auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), n);
            if (value == "auto")
                config.scale = 0;
            else if (error != std::errc() || end != value.data() + value.size() || n < 0.5f || n > 4)
                config.warnings.push_back("scale: expected auto or a number from 0.5 to 4");
            else
                config.scale = n;
        } else if (key == "restore_session" || key == "cookies" || key == "history" || key == "javascript") {
            bool& flag = key == "cookies" ? config.cookies : key == "history" ? config.history : key == "javascript" ? config.javascript : config.restoreSession;
            if (value == "true" || value == "yes" || value == "1")
                flag = true;
            else if (value == "false" || value == "no" || value == "0")
                flag = false;
            else
                config.warnings.push_back(key + ": expected true or false");
        } else {
            config.warnings.push_back("unknown setting '" + key + "'");
        }
    }
    return config;
}

std::filesystem::path configPath() { return baseDirectory("XDG_CONFIG_HOME", ".config") / "config"; }

Config loadConfig()
{
    std::filesystem::path path = configPath();
    std::error_code error;
    if (!std::filesystem::exists(path, error)) {
        std::filesystem::create_directories(path.parent_path(), error);
        std::ofstream(path) << defaultConfigText();
        return parseConfig(defaultConfigText());
    }
    std::ifstream file(path);
    std::stringstream text;
    text << file.rdbuf();
    Config config = parseConfig(text.str());
    for (auto& warning : config.warnings)
        warning = path.string() + ": " + warning;
    return config;
}

std::filesystem::path httpCachePath() { return baseDirectory("XDG_CACHE_HOME", ".cache") / "http"; }

std::filesystem::path cookiesPath() { return baseDirectory("XDG_DATA_HOME", ".local/share") / "cookies"; }

std::string readFile(const std::filesystem::path& path)
{
    std::ifstream file(path);
    std::stringstream text;
    text << file.rdbuf();
    return text.str();
}

void writeFile(const std::filesystem::path& path, const std::string& text)
{
    std::error_code error;
    std::filesystem::create_directories(path.parent_path(), error);
    std::ofstream(path, std::ios::trunc) << text;
}

std::filesystem::path sessionPath() { return baseDirectory("XDG_STATE_HOME", ".local/state") / "session"; }

std::vector<std::string> loadSession()
{
    std::vector<std::string> urls;
    std::ifstream file(sessionPath());
    for (std::string line; std::getline(file, line);) {
        std::string_view url = trim(line);
        if (!url.empty())
            urls.emplace_back(url);
    }
    return urls;
}

void saveSession(const std::vector<std::string>& urls)
{
    std::filesystem::path path = sessionPath();
    std::error_code error;
    std::filesystem::create_directories(path.parent_path(), error);
    std::ofstream file(path, std::ios::trunc);
    for (const auto& url : urls)
        file << url << '\n';
}

} // namespace vireo
