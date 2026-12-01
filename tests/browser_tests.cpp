#include <map>
#include <string>

#include "Config.h"
#include "Library.h"
#include "Test.h"
#include "UrlInput.h"
#include "talon/Page.h"

using namespace talon;
using test::expect;
using test::expectEqual;

namespace {

class FixedFont final : public layout::Font {
public:
    float measure(std::string_view text) const override { return static_cast<float>(text.size()) * 8; }
    float ascent() const override { return 12.8f; }
    float descent() const override { return 3.2f; }
    float lineSpacing() const override { return 20; }
    float size() const override { return 16; }
};

class FixedFonts final : public layout::FontProvider {
public:
    const layout::Font& font(const layout::FontDescription&) override { return m_font; }

private:
    FixedFont m_font;
};

std::string url(const std::string& input, std::string_view search = "https://search.example/?q=%s")
{
    auto u = vireo::urlFromUserInput(input, search);
    return u ? u->serialize() : "<none>";
}

} // namespace

int main()
{
    // --- Config ---
    auto defaults = vireo::parseConfig(vireo::defaultConfigText());
    expect("default config has no warnings", defaults.warnings.empty());
    expectEqual("default homepage", defaults.homepage, "about:home");
    expectEqual("default theme", defaults.theme, "light");

    auto config = vireo::parseConfig("# comment\n  homepage = https://example.com/#top  \ntheme=dark # trailing comment\n"
                                     "window_width = 1600\nscroll_step = 90\nrestore_session = no\n"
                                     "search = https://s.example/?q=%s\n");
    expect("valid config has no warnings", config.warnings.empty());
    expectEqual("homepage keeps a # inside the URL", config.homepage, "https://example.com/#top");
    expectEqual("theme", config.theme, "dark");
    expectEqual("window width", config.windowWidth, 1600);
    expectEqual("scroll step", config.scrollStep, 90.f);
    expect("restore_session off", !config.restoreSession);
    expectEqual("search", config.searchUrl, "https://s.example/?q=%s");
    expectEqual("scale defaults to auto", config.scale, 0.f);
    expectEqual("scale", vireo::parseConfig("scale = 1.5\n").scale, 1.5f);
    expectEqual("scale auto", vireo::parseConfig("scale = auto\n").scale, 0.f);
    expectEqual("bad scale", vireo::parseConfig("scale = 9\n").warnings.size(), size_t { 1 });

    auto bad = vireo::parseConfig("theme = purple\nwindow_width = huge\nsearch = https://no-slot.example/\ncolour = red\nnonsense\n");
    expectEqual("bad values are reported", bad.warnings.size(), 5u);
    expectEqual("bad values keep defaults", bad.theme, "light");
    expectEqual("bad width keeps default", bad.windowWidth, 1280);

    // --- Address bar input ---
    expectEqual("full URL", url("https://example.com/x"), "https://example.com/x");
    expectEqual("bare host", url("example.com"), "https://example.com/");
    expectEqual("search words", url("how do kestrels hover"), "https://search.example/?q=how+do+kestrels+hover");
    expectEqual("search escapes", url("c++ & rust"), "https://search.example/?q=c%2B%2B+%26+rust");
    expectEqual("about:home", url("about:home"), "about:home");
    expectEqual("single word searches", url("kestrel"), "https://search.example/?q=kestrel");
    expectEqual("empty", url("   "), "<none>");

    // --- Find in page ---
    FixedFonts fonts;
    net::Response response;
    response.url = *net::URL::parse("https://test.example/");
    response.status = 200;
    response.headers.add("Content-Type", "text/html");
    response.body = "<body style='margin:0'><p style='margin:0'>The Kestrel hovers. kestrels hunt.</p>"
                    "<div style='height:500px'></div><p style='margin:0'>A KESTREL.</p>"
                    "<div style='position:fixed;top:0'>kestrel bar</div>";
    auto page = Page::fromResponse(std::move(response), fonts, { 800, 300 }, Page::Subresources::None);
    auto matches = page->findText("kestrel");
    expectEqual("all matches, any case", matches.size(), 4u);
    if (matches.size() == 4) {
        // Reading order: the fixed bar (y 0) and the first line come first.
        int fixed = 0;
        for (const auto& m : matches)
            fixed += m.fixed;
        expectEqual("one match is in a fixed box", fixed, 1);
        const auto& first = matches[0].fixed ? matches[1] : matches[0];
        expectEqual("x of 'Kestrel' after 'The '", first.rect.x, 32.f);
        expectEqual("width of the match", first.rect.width, 56.f);
        expectEqual("last match is far down", matches.back().rect.y > 400, true);
    }
    expect("no matches", page->findText("falcon").empty());
    expect("empty query", page->findText("").empty());

    // --- History and bookmarks ---
    {
        vireo::History history;
        history.add({ 100, "https://example.com/", "Example Domain" });
        history.add({ 200, "https://news.example/a", "Kestrel\tnews" });
        history.add({ 300, "https://example.com/", "Example Domain" });
        vireo::History loaded;
        loaded.deserialize(history.serialize());
        expectEqual("history round trip", loaded.visits().size(), size_t { 3 });
        expectEqual("tabs in titles are cleaned", loaded.visits()[1].title, "Kestrel news");
        auto found = loaded.search("example", 10);
        expectEqual("one suggestion per URL", found.size(), size_t { 2 });
        expectEqual("most visited first", found[0].url, "https://example.com/");
        expectEqual("titles are searched", loaded.search("kestrel", 10).size(), size_t { 1 });
        expectEqual("every word must match", loaded.search("kestrel domain", 10).size(), size_t { 0 });
        expectEqual("case-insensitive", loaded.search("EXAMPLE dom", 10).size(), size_t { 1 });

        vireo::Bookmarks bookmarks;
        bookmarks.add({ "https://news.example/a", "News" });
        bookmarks.add({ "https://rust-lang.org/", "Rust" });
        bookmarks.add({ "https://news.example/a", "News again" });
        expectEqual("bookmarks replace by URL", bookmarks.list().size(), size_t { 2 });
        vireo::Bookmarks reloaded;
        reloaded.deserialize(bookmarks.serialize());
        expect("bookmark round trip", reloaded.contains("https://rust-lang.org/") && reloaded.list().back().title == "News again");
        reloaded.remove("https://rust-lang.org/");
        expect("remove", !reloaded.contains("https://rust-lang.org/"));

        auto suggestions = vireo::suggest(bookmarks, loaded, "news", 5);
        expect("bookmarks come first, without duplicates",
               suggestions.size() == 1 && suggestions[0].bookmarked && suggestions[0].title == "News again");
        expect("history page lists visits", vireo::historyPage(loaded, 400).find("Kestrel news") != std::string::npos);
        expect("history page escapes", vireo::historyPage([] { vireo::History h; h.add({ 1, "https://x/", "<b>" }); return h; }(), 2).find("&lt;b&gt;") != std::string::npos);
        expect("bookmarks page", vireo::bookmarksPage(bookmarks).find("https://rust-lang.org/") != std::string::npos);
        expect("empty start page section", vireo::bookmarksSection({}).empty());
        expect("history off", !vireo::parseConfig("history = no\n").history);
    }

    return test::summary("browser");
}
