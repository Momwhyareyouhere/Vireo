#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace vireo {

// User settings, read from ~/.config/vireo/config (key = value lines).
struct Config {
    std::string homepage = "about:home";
    std::string searchUrl = "https://html.duckduckgo.com/html/?q=%s"; // %s = the search words
    std::string theme = "light";                                      // light or dark
    int windowWidth = 1280;
    int windowHeight = 860;
    float scrollStep = 60;
    bool restoreSession = true;
    bool cookies = true;
    bool history = true; // remember visited pages
    bool javascript = true; // run page scripts
    std::string downloadDir; // empty: the system's Downloads folder
    int cacheMegabytes = 100; // HTTP cache on disk; 0 turns it off
    float scale = 0; // UI and page scale for the screen; 0 = ask the system (auto)

    std::vector<std::string> warnings; // unknown keys and bad values, for the user
};

Config parseConfig(std::string_view text);
std::string defaultConfigText();

// $XDG_CONFIG_HOME/vireo/config, else ~/.config/vireo/config
std::filesystem::path configPath();

// Reads the config file, writing a commented default one if there is none.
Config loadConfig();

// The tabs open when Vireo last closed, one URL per line.
std::filesystem::path sessionPath();
std::vector<std::string> loadSession();
void saveSession(const std::vector<std::string>& urls);

// The HTTP cache ($XDG_CACHE_HOME/vireo/http).
std::filesystem::path httpCachePath();

// Where cookies are kept between runs ($XDG_DATA_HOME/vireo/cookies).
std::filesystem::path cookiesPath();
std::string readFile(const std::filesystem::path& path);
void writeFile(const std::filesystem::path& path, const std::string& text);

} // namespace vireo
