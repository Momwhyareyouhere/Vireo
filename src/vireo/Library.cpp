#include "Library.h"

#include <algorithm>
#include <charconv>
#include <ctime>
#include <fstream>
#include <unordered_map>

#include "Config.h"

namespace vireo {

namespace {

// Tabs and line breaks would break the file format.
std::string clean(std::string_view s)
{
    std::string out(s);
    for (char& c : out) {
        if (c == '\t' || c == '\n' || c == '\r')
            c = ' ';
    }
    return out;
}

std::vector<std::string_view> fields(std::string_view line, size_t count)
{
    std::vector<std::string_view> out;
    while (out.size() + 1 < count) {
        size_t tab = line.find('\t');
        if (tab == std::string_view::npos)
            break;
        out.push_back(line.substr(0, tab));
        line.remove_prefix(tab + 1);
    }
    out.push_back(line);
    return out;
}

template<typename F>
void forEachLine(std::string_view text, F&& f)
{
    while (!text.empty()) {
        size_t end = text.find('\n');
        std::string_view line = text.substr(0, end);
        if (!line.empty() && line.back() == '\r')
            line.remove_suffix(1);
        if (!line.empty())
            f(line);
        text = end == std::string_view::npos ? std::string_view {} : text.substr(end + 1);
    }
}

std::string lowercase(std::string_view s)
{
    std::string out(s);
    for (char& c : out)
        c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    return out;
}

// Every word of the query appears in the URL or the title.
bool matches(std::string_view query, const std::string& url, const std::string& title)
{
    std::string haystack = lowercase(url) + " " + lowercase(title);
    std::string q = lowercase(query);
    size_t pos = 0;
    while (pos < q.size()) {
        size_t start = q.find_first_not_of(' ', pos);
        if (start == std::string::npos)
            break;
        size_t end = q.find(' ', start);
        std::string word = q.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (haystack.find(word) == std::string::npos)
            return false;
        pos = end == std::string::npos ? q.size() : end;
    }
    return true;
}

std::string dayLabel(int64_t time, int64_t now)
{
    auto day = [](int64_t t) {
        std::time_t tt = static_cast<std::time_t>(t);
        std::tm tm {};
        localtime_r(&tt, &tm);
        return tm;
    };
    std::tm a = day(time), b = day(now);
    if (a.tm_year == b.tm_year && a.tm_yday == b.tm_yday)
        return "Today";
    std::tm y = day(now - 86400);
    if (a.tm_year == y.tm_year && a.tm_yday == y.tm_yday)
        return "Yesterday";
    char buffer[64];
    std::strftime(buffer, sizeof buffer, "%A, %e %B %Y", &a);
    return buffer;
}

std::string clock(int64_t time)
{
    std::time_t tt = static_cast<std::time_t>(time);
    std::tm tm {};
    localtime_r(&tt, &tm);
    char buffer[16];
    std::strftime(buffer, sizeof buffer, "%H:%M", &tm);
    return buffer;
}

const char* kPageStyle = R"(<style>
  body { font-family: sans-serif; color: #1c1c1e; max-width: 760px; margin: 40px auto; padding: 0 24px }
  h1 { font-size: 30px; color: #2f6f4f; margin-bottom: 4px }
  h2 { font-size: 15px; color: #6b6b70; margin: 28px 0 8px; border-bottom: 1px solid #e2e2e6; padding-bottom: 4px }
  .row { display: flex; gap: 14px; padding: 5px 0 }
  .time { color: #8e8e93; width: 44px; flex: none }
  .title { white-space: nowrap; overflow: hidden; text-overflow: ellipsis }
  .url { color: #8e8e93; font-size: 13px; white-space: nowrap; overflow: hidden; text-overflow: ellipsis }
  .item { min-width: 0 }
  a { color: #1a5fd0; text-decoration: none }
  .note { color: #6b6b70 }
  .action { font-size: 14px }
</style>
)";

} // namespace

void History::add(Visit visit)
{
    visit.url = clean(visit.url);
    visit.title = clean(visit.title);
    m_visits.push_back(std::move(visit));
}

std::string History::line(const Visit& v) { return std::to_string(v.time) + '\t' + clean(v.url) + '\t' + clean(v.title) + '\n'; }

std::string History::serialize() const
{
    std::string out;
    for (const Visit& v : m_visits)
        out += line(v);
    return out;
}

void History::deserialize(std::string_view text)
{
    m_visits.clear();
    forEachLine(text, [&](std::string_view line) {
        auto f = fields(line, 3);
        if (f.size() < 2)
            return;
        Visit v;
        std::from_chars(f[0].data(), f[0].data() + f[0].size(), v.time);
        v.url = std::string(f[1]);
        v.title = f.size() > 2 ? std::string(f[2]) : std::string();
        if (!v.url.empty())
            m_visits.push_back(std::move(v));
    });
}

std::vector<Suggestion> History::search(std::string_view query, size_t limit) const
{
    struct Score {
        int count = 0;
        size_t last = 0; // index of the latest visit
        const Visit* visit = nullptr;
    };
    std::unordered_map<std::string, Score> scores;
    for (size_t i = 0; i < m_visits.size(); ++i) {
        const Visit& v = m_visits[i];
        Score& s = scores[v.url];
        ++s.count;
        s.last = i;
        if (!v.title.empty() || !s.visit)
            s.visit = &v;
    }
    std::vector<const Score*> found;
    for (const auto& [url, score] : scores) {
        if (matches(query, url, score.visit->title))
            found.push_back(&score);
    }
    std::sort(found.begin(), found.end(), [](const Score* a, const Score* b) {
        return a->count != b->count ? a->count > b->count : a->last > b->last;
    });
    std::vector<Suggestion> out;
    for (const Score* s : found) {
        if (out.size() >= limit)
            break;
        out.push_back({ s->visit->url, s->visit->title, false });
    }
    return out;
}

bool Bookmarks::contains(std::string_view url) const
{
    return std::any_of(m_list.begin(), m_list.end(), [&](const Bookmark& b) { return b.url == url; });
}

void Bookmarks::add(Bookmark bookmark)
{
    bookmark.url = clean(bookmark.url);
    bookmark.title = clean(bookmark.title);
    remove(bookmark.url);
    m_list.push_back(std::move(bookmark));
}

void Bookmarks::remove(std::string_view url)
{
    std::erase_if(m_list, [&](const Bookmark& b) { return b.url == url; });
}

std::string Bookmarks::serialize() const
{
    std::string out;
    for (const Bookmark& b : m_list)
        out += b.url + '\t' + b.title + '\n';
    return out;
}

void Bookmarks::deserialize(std::string_view text)
{
    m_list.clear();
    forEachLine(text, [&](std::string_view line) {
        auto f = fields(line, 2);
        if (!f[0].empty())
            m_list.push_back({ std::string(f[0]), f.size() > 1 ? std::string(f[1]) : std::string() });
    });
}

std::vector<Suggestion> Bookmarks::search(std::string_view query, size_t limit) const
{
    std::vector<Suggestion> out;
    for (const Bookmark& b : m_list) {
        if (out.size() < limit && matches(query, b.url, b.title))
            out.push_back({ b.url, b.title, true });
    }
    return out;
}

std::vector<Suggestion> suggest(const Bookmarks& bookmarks, const History& history, std::string_view query, size_t limit)
{
    std::vector<Suggestion> out = bookmarks.search(query, limit);
    for (Suggestion& s : history.search(query, limit)) {
        if (out.size() >= limit)
            break;
        bool seen = std::any_of(out.begin(), out.end(), [&](const Suggestion& o) { return o.url == s.url; });
        if (!seen)
            out.push_back(std::move(s));
    }
    return out;
}

std::string escapeHtml(std::string_view text)
{
    std::string out;
    for (char c : text) {
        switch (c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        default: out += c;
        }
    }
    return out;
}

std::string historyPage(const History& history, int64_t now)
{
    std::string html = "<!doctype html><title>History</title>" + std::string(kPageStyle) + "<h1>History</h1>";
    const auto& visits = history.visits();
    if (visits.empty())
        return html + "<p class=note>Pages you visit will show up here.</p>";
    html += "<p class=action><a href=\"about:history?clear\">Clear history</a></p>";
    std::string day;
    size_t shown = 0;
    for (auto it = visits.rbegin(); it != visits.rend() && shown < 1000; ++it, ++shown) {
        std::string label = dayLabel(it->time, now);
        if (label != day) {
            html += "<h2>" + escapeHtml(label) + "</h2>";
            day = label;
        }
        std::string title = it->title.empty() ? it->url : it->title;
        html += "<div class=row><span class=time>" + clock(it->time) + "</span><div class=item><div class=title><a href=\"" + escapeHtml(it->url)
            + "\">" + escapeHtml(title) + "</a></div><div class=url>" + escapeHtml(it->url) + "</div></div></div>";
    }
    return html;
}

std::string bookmarksPage(const Bookmarks& bookmarks)
{
    std::string html = "<!doctype html><title>Bookmarks</title>" + std::string(kPageStyle) + "<h1>Bookmarks</h1>";
    if (bookmarks.list().empty())
        return html + "<p class=note>Press <b>Ctrl+D</b> or click the star in the address bar to bookmark a page.</p>";
    for (auto it = bookmarks.list().rbegin(); it != bookmarks.list().rend(); ++it) {
        std::string title = it->title.empty() ? it->url : it->title;
        html += "<div class=row><div class=item><div class=title><a href=\"" + escapeHtml(it->url) + "\">" + escapeHtml(title)
            + "</a></div><div class=url>" + escapeHtml(it->url) + "</div></div></div>";
    }
    return html;
}

std::string bookmarksSection(const Bookmarks& bookmarks)
{
    if (bookmarks.list().empty())
        return {};
    std::string html = "<h2>Bookmarks</h2>\n<ul>\n";
    size_t shown = 0;
    for (auto it = bookmarks.list().rbegin(); it != bookmarks.list().rend() && shown < 12; ++it, ++shown) {
        std::string title = it->title.empty() ? it->url : it->title;
        html += "  <li><a href=\"" + escapeHtml(it->url) + "\">" + escapeHtml(title) + "</a></li>\n";
    }
    if (bookmarks.list().size() > shown)
        html += "  <li><a href=\"about:bookmarks\">All bookmarks</a></li>\n";
    return html + "</ul>\n";
}

std::filesystem::path historyPath() { return cookiesPath().parent_path() / "history"; }
std::filesystem::path bookmarksPath() { return cookiesPath().parent_path() / "bookmarks"; }

void appendFile(const std::filesystem::path& path, const std::string& text)
{
    std::error_code error;
    std::filesystem::create_directories(path.parent_path(), error);
    std::ofstream(path, std::ios::app) << text;
}

} // namespace vireo
