#include "Downloads.h"

#include <cstdio>
#include <cstdlib>

#include "Config.h"
#include "Library.h"
#include "talon/net/URL.h"

namespace vireo {

namespace {

std::string lowercase(std::string_view s)
{
    std::string out(s);
    for (char& c : out)
        c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    return out;
}

std::string_view trim(std::string_view s)
{
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t'))
        s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t'))
        s.remove_suffix(1);
    return s;
}

// No directories, no control characters, no hidden files, not too long.
std::string sanitize(std::string_view name)
{
    std::string out;
    for (char c : name) {
        auto u = static_cast<unsigned char>(c);
        out += (c == '/' || c == '\\' || u < 0x20 || u == 0x7F) ? '_' : c;
    }
    while (!out.empty() && (out.front() == '.' || out.front() == ' '))
        out.erase(out.begin());
    while (!out.empty() && (out.back() == '.' || out.back() == ' '))
        out.pop_back();
    if (out.size() > 200) {
        size_t dot = out.rfind('.');
        std::string ext = dot != std::string::npos && out.size() - dot <= 10 ? out.substr(dot) : "";
        out = out.substr(0, 200 - ext.size());
        while (!out.empty() && (static_cast<unsigned char>(out.back()) & 0xC0) == 0x80)
            out.pop_back(); // don't cut a UTF-8 character
        if (!out.empty() && static_cast<unsigned char>(out.back()) >= 0xC0)
            out.pop_back();
        out += ext;
    }
    return out.empty() ? "download" : out;
}

// filename*=UTF-8''na%C3%AFve.txt or filename="report.pdf" from a Content-Disposition.
std::string dispositionName(std::string_view header)
{
    std::string plain, extended;
    size_t pos = 0;
    while (pos < header.size()) {
        size_t semicolon = header.find(';', pos);
        // Semicolons inside quotes don't end the parameter.
        if (size_t quote = header.find('"', pos); quote != std::string_view::npos && quote < semicolon) {
            size_t close = header.find('"', quote + 1);
            semicolon = close == std::string_view::npos ? std::string_view::npos : header.find(';', close);
        }
        std::string_view part = trim(header.substr(pos, semicolon == std::string_view::npos ? std::string_view::npos : semicolon - pos));
        pos = semicolon == std::string_view::npos ? header.size() : semicolon + 1;
        size_t equals = part.find('=');
        if (equals == std::string_view::npos)
            continue;
        std::string key = lowercase(trim(part.substr(0, equals)));
        std::string_view value = trim(part.substr(equals + 1));
        if (key == "filename*") {
            size_t tick = value.find("''");
            if (tick != std::string_view::npos)
                extended = talon::net::percentDecode(value.substr(tick + 2));
        } else if (key == "filename") {
            if (value.size() >= 2 && value.front() == '"' && value.back() == '"')
                value = value.substr(1, value.size() - 2);
            plain = std::string(value);
        }
    }
    return extended.empty() ? plain : extended;
}

} // namespace

bool shouldDownload(const talon::net::Response& head)
{
    if (const std::string* disposition = head.headers.get("Content-Disposition")) {
        if (lowercase(trim(*disposition)).starts_with("attachment"))
            return true;
    }
    std::string mime = head.mimeType();
    if (mime.empty() || mime.starts_with("text/") || mime == "application/xhtml+xml" || mime.ends_with("json") || mime.ends_with("javascript")
        || mime.ends_with("xml"))
        return false;
    if (mime == "image/png" || mime == "image/jpeg" || mime == "image/gif" || mime == "image/webp" || mime == "image/svg+xml")
        return false;
    return true;
}

std::string downloadFileName(const talon::net::Response& head)
{
    if (const std::string* disposition = head.headers.get("Content-Disposition")) {
        std::string name = dispositionName(*disposition);
        if (!name.empty())
            return sanitize(name);
    }
    std::string path = head.url.path();
    std::string last = path.substr(path.rfind('/') + 1);
    return sanitize(talon::net::percentDecode(last));
}

std::filesystem::path uniquePath(const std::filesystem::path& dir, const std::string& name)
{
    std::error_code error;
    std::filesystem::path candidate = dir / name;
    auto taken = [&](const std::filesystem::path& p) {
        return std::filesystem::exists(p, error) || std::filesystem::exists(p.string() + ".part", error);
    };
    if (!taken(candidate))
        return candidate;
    std::filesystem::path stem = std::filesystem::path(name).stem(), ext = std::filesystem::path(name).extension();
    // "archive.tar.gz" -> "archive (1).tar.gz"
    if (stem.extension() == ".tar") {
        ext = stem.extension().string() + ext.string();
        stem = stem.stem();
    }
    for (int i = 1; i < 10000; ++i) {
        candidate = dir / (stem.string() + " (" + std::to_string(i) + ")" + ext.string());
        if (!taken(candidate))
            return candidate;
    }
    return dir / name;
}

std::filesystem::path downloadDirectory(const std::string& configured)
{
    const char* home = std::getenv("HOME");
    std::filesystem::path homeDir = home ? home : ".";
    auto expand = [&](std::string value) -> std::filesystem::path {
        if (value.starts_with("~/"))
            return homeDir / value.substr(2);
        if (value.starts_with("$HOME/"))
            return homeDir / value.substr(6);
        if (value.starts_with("\"$HOME/") && value.ends_with('"'))
            return homeDir / value.substr(7, value.size() - 8);
        return value;
    };
    if (!configured.empty())
        return expand(configured);
    if (const char* xdg = std::getenv("XDG_DOWNLOAD_DIR"); xdg && *xdg)
        return expand(xdg);
    // ~/.config/user-dirs.dirs: XDG_DOWNLOAD_DIR="$HOME/Downloads"
    const char* config = std::getenv("XDG_CONFIG_HOME");
    std::filesystem::path dirs = (config && *config ? std::filesystem::path(config) : homeDir / ".config") / "user-dirs.dirs";
    std::string text = readFile(dirs);
    if (size_t at = text.find("XDG_DOWNLOAD_DIR="); at != std::string::npos) {
        size_t end = text.find('\n', at);
        std::string value(trim(std::string_view(text).substr(at + 17, end == std::string::npos ? std::string::npos : end - at - 17)));
        if (!value.empty())
            return expand(value);
    }
    return homeDir / "Downloads";
}

std::string formatBytes(uint64_t bytes)
{
    char buffer[32];
    auto b = static_cast<double>(bytes);
    if (bytes < 1024)
        std::snprintf(buffer, sizeof buffer, "%llu bytes", static_cast<unsigned long long>(bytes));
    else if (bytes < 1024 * 1024)
        std::snprintf(buffer, sizeof buffer, "%.1f KB", b / 1024);
    else if (bytes < 1024ull * 1024 * 1024)
        std::snprintf(buffer, sizeof buffer, "%.1f MB", b / (1024 * 1024));
    else
        std::snprintf(buffer, sizeof buffer, "%.2f GB", b / (1024.0 * 1024 * 1024));
    return buffer;
}

std::string Download::status()
{
    uint64_t got = received;
    int64_t all = total;
    switch (state.load()) {
    case State::Running:
        return all >= 0 ? formatBytes(got) + " of " + formatBytes(static_cast<uint64_t>(all)) : formatBytes(got);
    case State::Done:
        return "Done, " + formatBytes(got);
    case State::Cancelled:
        return "Cancelled";
    case State::Failed: {
        std::lock_guard lock(mutex);
        return "Failed: " + error;
    }
    }
    return {};
}

std::string downloadsPage(const std::vector<Download*>& downloads)
{
    std::string html = "<!doctype html><title>Downloads</title><style>"
                       "body { font-family: sans-serif; color: #1c1c1e; max-width: 760px; margin: 40px auto; padding: 0 24px }"
                       "h1 { font-size: 30px; color: #2f6f4f } .row { padding: 10px 0; border-bottom: 1px solid #e2e2e6 }"
                       ".name { font-weight: bold } .info { color: #6b6b70; font-size: 14px; margin-top: 3px }"
                       "a { color: #1a5fd0; text-decoration: none } .note { color: #6b6b70 }</style><h1>Downloads</h1>";
    if (downloads.empty())
        return html + "<p class=note>Files you download will show up here.</p>";
    for (auto it = downloads.rbegin(); it != downloads.rend(); ++it) {
        Download& d = **it;
        std::string id = std::to_string(d.id);
        std::string action;
        if (d.state == Download::State::Running)
            action = " &middot; <a href=\"about:downloads?cancel=" + id + "\">Cancel</a>";
        else if (d.state == Download::State::Done)
            action = " &middot; <a href=\"about:downloads?show=" + id + "\">Show in folder</a>";
        html += "<div class=row><div class=name>" + escapeHtml(d.name) + "</div><div class=info>" + escapeHtml(d.status()) + action
            + "</div><div class=info>" + escapeHtml(d.path.string()) + "</div></div>";
    }
    return html;
}

} // namespace vireo
