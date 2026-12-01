#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

// Saved history and bookmarks: what the user's visited and kept.
namespace vireo {

struct Visit {
    int64_t time = 0; // seconds since 1970
    std::string url;
    std::string title;
};

struct Suggestion {
    std::string url;
    std::string title;
    bool bookmarked = false;
};

class History {
public:
    void add(Visit visit);
    void clear() { m_visits.clear(); }
    const std::vector<Visit>& visits() const { return m_visits; } // oldest first

    // One line per visit: "time<TAB>url<TAB>title".
    static std::string line(const Visit& visit);
    std::string serialize() const;
    void deserialize(std::string_view text);

    // URLs whose address or title contains every word of `query`, most
    // visited (and then most recent) first.
    std::vector<Suggestion> search(std::string_view query, size_t limit) const;

private:
    std::vector<Visit> m_visits;
};

struct Bookmark {
    std::string url;
    std::string title;
};

class Bookmarks {
public:
    bool contains(std::string_view url) const;
    void add(Bookmark bookmark); // replaces one with the same URL
    void remove(std::string_view url);
    const std::vector<Bookmark>& list() const { return m_list; }

    std::string serialize() const; // "url<TAB>title" lines
    void deserialize(std::string_view text);
    std::vector<Suggestion> search(std::string_view query, size_t limit) const;

private:
    std::vector<Bookmark> m_list;
};

// Address bar suggestions: bookmarks first, then history, no duplicates.
std::vector<Suggestion> suggest(const Bookmarks& bookmarks, const History& history, std::string_view query, size_t limit);

// Built-in pages (about:history, about:bookmarks) as HTML.
std::string historyPage(const History& history, int64_t now);
std::string bookmarksPage(const Bookmarks& bookmarks);
// The start page's bookmarks list ("" if there are none).
std::string bookmarksSection(const Bookmarks& bookmarks);

std::string escapeHtml(std::string_view text);

// $XDG_DATA_HOME/vireo/history and .../bookmarks
std::filesystem::path historyPath();
std::filesystem::path bookmarksPath();
void appendFile(const std::filesystem::path& path, const std::string& text);

} // namespace vireo
