#include "BrowserWindow.h"

#include <algorithm>
#include <cstdio>
#include <expected>
#include <functional>
#include <fstream>
#include <ctime>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include <SDL3/SDL.h>

#include "talon/gfx/Path.h"
#include "Config.h"
#include "talon/net/Cache.h"
#include "Downloads.h"
#include "Library.h"
#include "UrlInput.h"
#include "talon/Page.h"
#include "talon/gfx/Canvas.h"
#include "talon/net/Cookies.h"

namespace vireo {

namespace {

using talon::gfx::Color;

constexpr int kTabStripHeight = 34;
constexpr int kToolbarHeight = 44;
constexpr int kChromeHeight = kTabStripHeight + kToolbarHeight;
constexpr int kFindBarHeight = 38;
constexpr int kShelfHeight = 44;
constexpr int kFieldHeight = 30;
constexpr float kMaxTabWidth = 220;

struct Theme {
    Color tabStrip, tab, toolbar, border, icon, iconDisabled;
    Color field, fieldBorder, focus, selection, text, mutedText;
    Color findMatch, findCurrent;
    Color pageSelection; // selected page text, drawn over it
};

Theme lightTheme()
{
    return { { 222, 222, 226, 255 }, { 236, 236, 239, 255 }, { 246, 246, 247, 255 }, { 210, 210, 216, 255 },
             { 60, 60, 67, 255 }, { 190, 190, 196, 255 }, { 255, 255, 255, 255 }, { 200, 200, 206, 255 },
             { 52, 120, 246, 255 }, { 180, 213, 254, 255 }, { 28, 28, 30, 255 }, { 120, 120, 128, 255 },
             { 255, 230, 0, 110 }, { 255, 150, 0, 170 }, { 52, 120, 246, 80 } };
}

Theme darkTheme()
{
    return { { 24, 25, 28, 255 }, { 36, 37, 41, 255 }, { 43, 44, 49, 255 }, { 20, 20, 23, 255 },
             { 220, 220, 226, 255 }, { 105, 105, 112, 255 }, { 30, 31, 35, 255 }, { 70, 71, 78, 255 },
             { 96, 156, 255, 255 }, { 50, 85, 140, 255 }, { 236, 236, 240, 255 }, { 150, 150, 158, 255 },
             { 255, 230, 0, 110 }, { 255, 150, 0, 170 }, { 96, 156, 255, 90 } };
}

const char* kStartPage = R"HTML(<!doctype html>
<title>Vireo</title>
<style>
  body { font-family: sans-serif; color: #1c1c1e; max-width: 640px; margin: 64px auto; padding: 0 24px }
  h1 { font-size: 44px; margin: 0 0 4px; color: #2f6f4f }
  p.tag { color: #6b6b70; margin-top: 0; font-size: 18px }
  h2 { font-size: 16px; margin-top: 32px; color: #3a3a3c }
  li { margin: 6px 0 }
  code { background: #f0f0f2; padding: 1px 5px }
</style>
<h1>Vireo</h1>
<p class=tag>A lightweight, fast, hackable browser &middot; Talon engine</p>
<h2>Try</h2>
<ul>
  <li><a href="https://en.wikipedia.org/wiki/Kestrel">Wikipedia: Kestrel</a></li>
  <li><a href="https://news.ycombinator.com/">Hacker News</a></li>
  <li><a href="https://www.rust-lang.org/">rust-lang.org</a></li>
  <li><a href="https://info.cern.ch/hypertext/WWW/TheProject.html">The first website (1991)</a></li>
</ul>
<h2>Keys</h2>
<ul>
  <li><code>Ctrl+T</code> new tab &middot; <code>Ctrl+W</code> close &middot; <code>Ctrl+Shift+T</code> reopen &middot; <code>Ctrl+Tab</code>, <code>Ctrl+1</code>&hellip;<code>9</code> switch</li>
  <li><code>Ctrl+L</code> address bar &middot; <code>Ctrl+F</code> find &middot; <code>F3</code> next match</li>
  <li><code>Alt+Left</code> / <code>Alt+Right</code> back / forward &middot; <code>F5</code> reload &middot; <code>Esc</code> stop</li>
  <li>Middle-click or <code>Ctrl</code>+click a link: open it in a new tab</li>
  <li><code>Ctrl+D</code> bookmark &middot; <code>Ctrl+H</code> history &middot; <code>Ctrl+J</code> downloads &middot; <code>Ctrl+=</code> / <code>Ctrl+-</code> zoom</li>
  <li><code>Space</code>, arrows, <code>PgUp</code>/<code>PgDn</code>, <code>Home</code>/<code>End</code> scroll &middot; <code>Ctrl+Q</code> quit</li>
</ul>
<p>Type words instead of a URL to search the web. Settings live in <code>~/.config/vireo/config</code>.</p>
)HTML";

std::string escapeHtml(std::string_view text)
{
    std::string out;
    for (char c : text) {
        if (c == '<')
            out += "&lt;";
        else if (c == '&')
            out += "&amp;";
        else
            out += c;
    }
    return out;
}

talon::net::Response htmlResponse(const std::string& html, const talon::net::URL& url)
{
    talon::net::Response response;
    response.url = url;
    response.status = 200;
    response.headers.add("Content-Type", "text/html; charset=utf-8");
    response.body = html;
    return response;
}

// A single-line text field with a caret (UTF-8 aware).
struct TextField {
    std::string text;
    size_t caret = 0;
    bool selectAll = false;

    void set(std::string value)
    {
        text = std::move(value);
        caret = text.size();
        selectAll = true;
    }
    void insert(std::string_view s)
    {
        if (selectAll) {
            text.clear();
            caret = 0;
            selectAll = false;
        }
        std::string clean;
        for (char c : s) {
            if (c != '\n' && c != '\r')
                clean += c;
        }
        text.insert(caret, clean);
        caret += clean.size();
    }
    size_t previous(size_t pos) const
    {
        if (pos == 0)
            return 0;
        --pos;
        while (pos > 0 && (static_cast<unsigned char>(text[pos]) & 0xC0) == 0x80)
            --pos;
        return pos;
    }
    size_t next(size_t pos) const
    {
        if (pos >= text.size())
            return text.size();
        ++pos;
        while (pos < text.size() && (static_cast<unsigned char>(text[pos]) & 0xC0) == 0x80)
            ++pos;
        return pos;
    }
    // Handles an editing key; returns true if the text changed.
    bool key(SDL_Keycode key, bool ctrl)
    {
        switch (key) {
        case SDLK_BACKSPACE:
            if (selectAll) {
                insert("");
                return true;
            }
            if (caret > 0) {
                size_t start = previous(caret);
                text.erase(start, caret - start);
                caret = start;
                return true;
            }
            return false;
        case SDLK_DELETE:
            if (selectAll) {
                insert("");
                return true;
            }
            if (caret < text.size()) {
                text.erase(caret, next(caret) - caret);
                return true;
            }
            return false;
        case SDLK_LEFT:
            caret = selectAll ? 0 : previous(caret);
            selectAll = false;
            return false;
        case SDLK_RIGHT:
            caret = selectAll ? text.size() : next(caret);
            selectAll = false;
            return false;
        case SDLK_HOME:
            caret = 0;
            selectAll = false;
            return false;
        case SDLK_END:
            caret = text.size();
            selectAll = false;
            return false;
        case SDLK_A:
            if (ctrl)
                selectAll = true;
            return false;
        case SDLK_C:
            if (ctrl)
                SDL_SetClipboardText(text.c_str());
            return false;
        case SDLK_V:
            if (ctrl) {
                if (char* clip = SDL_GetClipboardText()) {
                    insert(clip);
                    SDL_free(clip);
                    return true;
                }
            }
            return false;
        default:
            return false;
        }
    }
};

// A page load running on a background thread. The worker fills in results
// under `mutex` and wakes the window with an SDL event carrying the job; the
// window takes ownership of the page, so threads never share a page.
struct LoadJob {
    talon::net::Request request;
    talon::net::URL url; // request.url, for display
    int historyTarget = -1; // -1: push a new history entry
    bool revalidate = false; // a reload: ask the server about the page even if cached
    talon::net::HttpCache* cache = nullptr;
    std::mutex mutex;
    bool pageReady = false, committed = false;
    std::unique_ptr<talon::layout::FontProvider> fonts;
    std::unique_ptr<talon::Page> page;
    std::string error;
    size_t pendingImages = 0;
    bool imagesReady = false, imagesTaken = false;
    talon::Page::ImageMap images;
    std::shared_ptr<Download> download; // set when the response turned out to be a download
    std::atomic<bool> finished { false };
};

// Writes a response body to a file in the downloads folder, if it's a
// download; the load job then belongs to the downloads list, not the tab.
class DownloadSink final : public talon::net::BodySink {
public:
    DownloadSink(LoadJob& job, std::filesystem::path dir, int id, std::stop_token stop, std::function<void()> notify)
        : m_job(job), m_dir(std::move(dir)), m_id(id), m_stop(std::move(stop)), m_notify(std::move(notify))
    {
    }

    bool wants(const talon::net::Response& head) override
    {
        if (m_stop.stop_requested() || !shouldDownload(head))
            return false;
        auto d = std::make_shared<Download>();
        d->id = m_id;
        d->url = head.url.serialize();
        std::error_code error;
        std::filesystem::create_directories(m_dir, error);
        d->path = uniquePath(m_dir, downloadFileName(head));
        d->name = d->path.filename().string();
        m_file.open(partPath(*d), std::ios::binary | std::ios::trunc);
        if (!m_file) {
            d->state = Download::State::Failed;
            d->error = "can't write to " + m_dir.string();
        }
        {
            std::lock_guard lock(m_job.mutex);
            m_job.download = d;
        }
        m_download = std::move(d);
        m_notify();
        return true;
    }

    bool write(std::string_view data, uint64_t received, std::optional<uint64_t> total) override
    {
        if (!m_file)
            return false;
        m_file.write(data.data(), static_cast<std::streamsize>(data.size()));
        m_download->received = received;
        if (total)
            m_download->total = static_cast<int64_t>(*total);
        auto now = std::chrono::steady_clock::now();
        if (now - m_lastNotify > std::chrono::milliseconds(150)) {
            m_lastNotify = now;
            m_notify();
        }
        return m_file.good() && !m_stop.stop_requested();
    }

    // After the load: keep the file or clean up.
    void finish(const std::expected<talon::net::Response, std::string>& result)
    {
        if (!m_download)
            return;
        Download& d = *m_download;
        bool ok = m_file.good() && result.has_value();
        m_file.close();
        std::error_code error;
        if (ok) {
            std::filesystem::rename(partPath(d), d.path, error);
            ok = !error;
        }
        if (ok) {
            d.state = Download::State::Done;
        } else {
            std::filesystem::remove(partPath(d), error);
            if (d.state == Download::State::Running) {
                if (m_stop.stop_requested()) {
                    d.state = Download::State::Cancelled;
                } else {
                    std::lock_guard lock(d.mutex);
                    d.error = result ? "can't save the file" : result.error();
                    d.state = Download::State::Failed;
                }
            }
        }
    }

    bool took() const { return m_download != nullptr; }

private:
    static std::filesystem::path partPath(const Download& d) { return d.path.string() + ".part"; }

    LoadJob& m_job;
    std::filesystem::path m_dir;
    int m_id;
    std::stop_token m_stop;
    std::function<void()> m_notify;
    std::shared_ptr<Download> m_download;
    std::ofstream m_file;
    std::chrono::steady_clock::time_point m_lastNotify {};
};

void runLoadJob(LoadJob& job, talon::layout::Viewport viewport, Uint32 eventType, talon::net::CookieJar* cookies,
                std::filesystem::path downloadDir, int downloadId, std::stop_token stop)
{
    auto notify = [&] {
        SDL_Event event {};
        event.type = eventType;
        event.user.data1 = &job;
        SDL_PushEvent(&event);
    };
    talon::net::LoadOptions options;
    options.stop = stop;
    options.cookies = cookies;
    options.cache = job.cache;
    options.revalidate = job.revalidate;

    // FreeType isn't thread-safe, so every load gets its own fonts; the page
    // keeps using them on the window's thread afterwards.
    DownloadSink sink(job, std::move(downloadDir), downloadId, stop, notify);
    options.sink = &sink;
    auto response = talon::net::load(job.request, options);
    if (sink.took()) { // a download, written to disk while it loaded
        sink.finish(response);
        job.finished = true;
        notify();
        return;
    }
    options.sink = nullptr;
    options.revalidate = false; // a reload revalidates the page; its resources follow the usual rules
    if (stop.stop_requested()) {
        job.finished = true;
        return;
    }
    auto fonts = talon::layout::createSystemFontProvider();
    std::expected<std::unique_ptr<talon::Page>, std::string> page = std::unexpected(response ? std::string() : response.error());
    if (response)
        page = talon::Page::fromResponse(std::move(*response), *fonts, viewport, talon::Page::Subresources::Stylesheets, options);
    if (stop.stop_requested()) {
        job.finished = true;
        return;
    }

    std::vector<std::string> images;
    {
        std::lock_guard lock(job.mutex);
        if (page) {
            images = (*page)->pendingImageUrls();
            job.pendingImages = images.size();
            job.page = std::move(*page);
            job.fonts = std::move(fonts);
        } else {
            job.error = page.error();
        }
        job.pageReady = true;
    }
    notify(); // show the page now; images follow

    if (!images.empty() && !stop.stop_requested()) {
        auto loaded = talon::Page::fetchImages(images, options);
        std::lock_guard lock(job.mutex);
        job.images = std::move(loaded);
        job.imagesReady = true;
    }
    job.finished = true;
    notify();
}

// Vireo's own drawing in "UI units": on a high-DPI screen every unit is
// `scale` device pixels, so the tabs and toolbar keep their size and stay sharp.
class UiCanvas {
public:
    UiCanvas(talon::gfx::Canvas& canvas, const float& scale) : m_canvas(canvas), m_scale(scale) {}
    talon::gfx::Canvas& device() { return m_canvas; }
    float scale() const { return m_scale; }
    int width() const { return static_cast<int>(static_cast<float>(m_canvas.width()) / m_scale); }
    int height() const { return static_cast<int>(static_cast<float>(m_canvas.height()) / m_scale); }
    void fillRect(float x, float y, float w, float h, Color c) { m_canvas.fillRect(x * m_scale, y * m_scale, w * m_scale, h * m_scale, c); }
    void drawLine(float x0, float y0, float x1, float y1, float thickness, Color c)
    {
        m_canvas.drawLine(x0 * m_scale, y0 * m_scale, x1 * m_scale, y1 * m_scale, thickness * m_scale, c);
    }
    void fillCircle(float cx, float cy, float r, Color c) { m_canvas.fillCircle(cx * m_scale, cy * m_scale, r * m_scale, c); }
    void strokeCircle(float cx, float cy, float r, float thickness, Color c)
    {
        m_canvas.strokeCircle(cx * m_scale, cy * m_scale, r * m_scale, thickness * m_scale, c);
    }
    void setClip(int x, int y, int w, int h)
    {
        auto d = [&](int v) { return static_cast<int>(std::lround(static_cast<float>(v) * m_scale)); };
        m_canvas.setClip(d(x), d(y), d(x + w) - d(x), d(y + h) - d(y));
    }
    void resetClip() { m_canvas.resetClip(); }
    void fillPolygon(const std::vector<talon::gfx::Point>& points, Color c)
    {
        talon::gfx::Path::Contour contour;
        for (auto p : points)
            contour.points.push_back({ p.x * m_scale, p.y * m_scale });
        contour.closed = true;
        talon::gfx::fillPolygons(m_canvas, { contour }, talon::gfx::FillRule::NonZero, c);
    }

private:
    talon::gfx::Canvas& m_canvas;
    const float& m_scale;
};

// A font for Vireo's own text: measured in UI units, drawn at device size.
class UiFont {
public:
    UiFont(const talon::layout::Font& device, float scale) : m_device(device), m_scale(scale) {}
    float measure(std::string_view text) const { return m_device.measure(text) / m_scale; }
    float ascent() const { return m_device.ascent() / m_scale; }
    float descent() const { return m_device.descent() / m_scale; }
    void draw(UiCanvas& canvas, std::string_view text, float x, float baseline, Color color) const
    {
        m_device.draw(canvas.device(), text, x * m_scale, baseline * m_scale, color);
    }

private:
    const talon::layout::Font& m_device;
    float m_scale;
};

struct Tab {
    // The page's fonts are declared first so they outlive the page.
    std::unique_ptr<talon::layout::FontProvider> pageFonts;
    std::unique_ptr<talon::Page> page;
    std::vector<talon::net::URL> history;
    int historyIndex = -1;
    float scrollY = 0;
    float zoom = 1;
    std::shared_ptr<LoadJob> job;
    std::jthread jobThread;
    std::string status;

    bool loading() const { return job != nullptr; }
};

struct Rect {
    float x = 0, y = 0, w = 0, h = 0;
    bool contains(float px, float py) const { return px >= x && px < x + w && py >= y && py < y + h; }
};

class BrowserWindow {
public:
    explicit BrowserWindow(Config config)
        : m_config(std::move(config))
        , m_theme(m_config.theme == "dark" ? darkTheme() : lightTheme())
    {
    }

    ~BrowserWindow()
    {
        // Stop and join every load before SDL goes away.
        for (auto& tab : m_tabs) {
            if (tab->job)
                tab->jobThread.request_stop();
        }
        for (auto& retired : m_retired)
            retired.thread.request_stop();
        m_tabs.clear();
        m_retired.clear();
        for (SDL_Cursor* cursor : { m_arrowCursor, m_handCursor, m_textCursor }) {
            if (cursor)
                SDL_DestroyCursor(cursor);
        }
        if (m_texture)
            SDL_DestroyTexture(m_texture);
        if (m_renderer)
            SDL_DestroyRenderer(m_renderer);
        if (m_window)
            SDL_DestroyWindow(m_window);
        SDL_Quit();
    }

    bool init()
    {
        if (!SDL_Init(SDL_INIT_VIDEO)) {
            std::cerr << "vireo: cannot start SDL: " << SDL_GetError() << "\n";
            return false;
        }
        m_window = SDL_CreateWindow("Vireo", m_config.windowWidth, m_config.windowHeight, SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
        if (!m_window) {
            std::cerr << "vireo: cannot open a window: " << SDL_GetError() << "\n";
            return false;
        }
        m_renderer = SDL_CreateRenderer(m_window, nullptr);
        if (!m_renderer) {
            std::cerr << "vireo: cannot create a renderer: " << SDL_GetError() << "\n";
            return false;
        }
        SDL_SetRenderVSync(m_renderer, 1);
        m_arrowCursor = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_DEFAULT);
        m_handCursor = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_POINTER);
        m_textCursor = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_TEXT);
        m_fonts = talon::layout::createSystemFontProvider();
        talon::Page::setScriptingEnabled(m_config.javascript);
        // localStorage lasts between runs like cookies do (and not when they're off).
        bool keepStorage = m_config.cookies && (!std::getenv("VIREO_SNAPSHOT") || std::getenv("VIREO_SNAPSHOT_LIBRARY"));
        talon::Page::setStorageDirectory(keepStorage ? cookiesPath().parent_path() / "storage" : std::filesystem::path {});
        m_loadEvent = SDL_RegisterEvents(1);
        m_fetchEvent = SDL_RegisterEvents(1);
        if (m_config.cookies && !std::getenv("VIREO_SNAPSHOT"))
            m_cookies.deserialize(readFile(cookiesPath()));
        m_keepLibrary = !std::getenv("VIREO_SNAPSHOT") || std::getenv("VIREO_SNAPSHOT_LIBRARY");
        if (m_config.cacheMegabytes > 0 && m_keepLibrary)
            m_cache = std::make_unique<talon::net::HttpCache>(httpCachePath(), static_cast<uint64_t>(m_config.cacheMegabytes) * 1024 * 1024);
        if (m_keepLibrary) {
            m_bookmarks.deserialize(readFile(bookmarksPath()));
            if (m_config.history) {
                m_history.deserialize(readFile(historyPath()));
                constexpr size_t kMaxVisits = 20000;
                if (m_history.visits().size() > kMaxVisits) { // keep the newest half
                    History kept;
                    for (size_t i = m_history.visits().size() - kMaxVisits / 2; i < m_history.visits().size(); ++i)
                        kept.add(m_history.visits()[i]);
                    m_history = std::move(kept);
                    writeFile(historyPath(), m_history.serialize());
                }
            }
        }

        updateScale();
        int w = 0, h = 0;
        SDL_GetWindowSizeInPixels(m_window, &w, &h);
        resize(w, h);
        return true;
    }

    // How many device pixels a UI unit is: the screen's scale (a high-DPI
    // screen says 2, or 1.5 with fractional scaling), or `scale` from the config.
    void updateScale()
    {
        float density = SDL_GetWindowPixelDensity(m_window);
        if (density <= 0)
            density = 1;
        float scale = m_config.scale > 0 ? m_config.scale : SDL_GetWindowDisplayScale(m_window);
        if (scale <= 0)
            scale = density;
        m_scale = std::clamp(scale, 0.5f, 4.f);
        m_mouseFactor = density / m_scale;
    }

    void openInitial(const std::vector<std::string>& inputs)
    {
        std::vector<std::string> targets = inputs;
        bool fromSession = false;
        if (targets.empty() && m_config.restoreSession && !std::getenv("VIREO_SNAPSHOT")) {
            targets = loadSession();
            fromSession = true;
        }
        if (targets.empty())
            targets.push_back(m_config.homepage);
        for (const std::string& target : targets) {
            Tab& t = newTab();
            auto url = fromSession ? talon::net::URL::parse(target) : std::nullopt;
            if (url)
                load(t, *url, -1);
            else
                navigate(t, target);
        }
        m_active = 0;
        tabChanged();
    }

    int run()
    {
        render();
        bool running = true;
        while (running) {
            // Sleep until something happens; while a tab loads, wake ~20
            // times a second to animate the loading bar (tabs and toolbar only).
            SDL_Event event;
            bool anyLoading = std::any_of(m_tabs.begin(), m_tabs.end(), [](const auto& t) { return t->loading(); });
            std::optional<double> wait = timerWait();
            if (anyLoading || std::getenv("VIREO_SNAPSHOT")) // snapshots poll until they're ready
                wait = wait ? std::min(*wait, 50.0) : 50.0;
            bool got = wait ? SDL_WaitEventTimeout(&event, static_cast<Sint32>(std::ceil(*wait))) : SDL_WaitEvent(&event);
            if (!got && !wait)
                break;
            if (got) {
                do {
                    running = handle(event) && running;
                } while (running && SDL_PollEvent(&event));
            }
            if (running)
                runPageTimers();
            if (running && m_dirty)
                render();
            else if (running && anyLoading)
                renderChrome();
            if (running && snapshotReady())
                running = false;
        }
        if (m_config.restoreSession && !std::getenv("VIREO_SNAPSHOT"))
            saveSession(sessionUrls());
        if (m_config.cookies && !std::getenv("VIREO_SNAPSHOT"))
            writeFile(cookiesPath(), m_cookies.serialize());
        return 0;
    }

private:
    // --- Tabs ---------------------------------------------------------------

    Tab& tab() { return *m_tabs[m_active]; }
    const Tab& tab() const { return *m_tabs[m_active]; }

    Tab& newTab()
    {
        m_tabs.push_back(std::make_unique<Tab>());
        return *m_tabs.back();
    }

    void openTab(const std::string& input, bool activate)
    {
        Tab& t = newTab();
        size_t index = m_tabs.size() - 1;
        navigate(t, input);
        if (activate) {
            m_active = index;
            tabChanged();
        }
        m_dirty = true;
    }

    void openUrlInTab(const talon::net::URL& url, bool activate)
    {
        Tab& t = newTab();
        load(t, url, -1);
        if (activate) {
            m_active = m_tabs.size() - 1;
            tabChanged();
        }
        m_dirty = true;
    }

    // Returns false when the last tab was closed (time to quit).
    bool closeTab(size_t index)
    {
        Tab& t = *m_tabs[index];
        if (t.page)
            m_closedTabs.push_back(t.page->url().serialize());
        retireJob(t);
        m_tabs.erase(m_tabs.begin() + static_cast<ptrdiff_t>(index));
        if (m_tabs.empty())
            return false;
        if (m_active > index || m_active >= m_tabs.size())
            m_active = m_active > 0 ? m_active - 1 : 0;
        tabChanged();
        return true;
    }

    void selectTab(size_t index)
    {
        if (index >= m_tabs.size() || index == m_active)
            return;
        m_active = index;
        tabChanged();
    }

    void tabChanged()
    {
        closeSelect();
        setFocus(Focus::Page);
        if (tab().page)
            fit(tab());
        m_findDirty = true;
        m_hoverLink.clear();
        updateTitle();
        m_dirty = true;
    }

    std::vector<std::string> sessionUrls() const
    {
        std::vector<std::string> urls;
        for (const auto& t : m_tabs) {
            if (t->page)
                urls.push_back(t->page->url().serialize());
            else if (t->job)
                urls.push_back(t->job->url.serialize());
        }
        return urls;
    }

    // --- Navigation ---------------------------------------------------------

    // Lays the tab's page out for the window size, its zoom and the screen.
    void fit(Tab& t)
    {
        if (t.page)
            t.page->setZoom(t.zoom, m_scale, viewport());
    }

    static constexpr float kZoomLevels[] = { 0.3f, 0.5f, 0.67f, 0.75f, 0.8f, 0.9f, 1.f, 1.1f, 1.25f, 1.5f, 1.75f, 2.f, 2.5f, 3.f, 4.f };

    // steps: +1 / -1 to the next level, 0 back to 100%
    void zoomBy(int steps)
    {
        Tab& t = tab();
        float zoom = 1;
        if (steps > 0) {
            zoom = kZoomLevels[std::size(kZoomLevels) - 1];
            for (float level : kZoomLevels) {
                if (level > t.zoom + 0.001f) {
                    zoom = level;
                    break;
                }
            }
        } else if (steps < 0) {
            zoom = kZoomLevels[0];
            for (float level : kZoomLevels) {
                if (level < t.zoom - 0.001f)
                    zoom = level;
            }
        }
        if (zoom == t.zoom)
            return;
        // Keep the same part of the page in view.
        float fraction = t.page && t.page->contentHeight() > 0 ? t.scrollY / t.page->contentHeight() : 0;
        t.zoom = zoom;
        fit(t);
        if (t.page)
            scrollTo(fraction * t.page->contentHeight());
        m_findDirty = true;
        m_dirty = true;
    }

    talon::layout::Viewport viewport() const
    {
        int pageHeight = m_ui.height() - kChromeHeight - (m_findOpen ? kFindBarHeight : 0) - shelfHeight();
        return { static_cast<float>(m_ui.width()), static_cast<float>(std::max(1, pageHeight)) };
    }

    // about:home, about:history, about:bookmarks; nullptr for other URLs.
    std::unique_ptr<talon::Page> builtinPage(const talon::net::URL& url)
    {
        std::string address = url.serialize();
        std::string html;
        if (address == "about:home") {
            html = kStartPage;
            if (size_t at = html.find("<h2>Try</h2>"); at != std::string::npos)
                html.insert(at, bookmarksSection(m_bookmarks));
        } else if (address == "about:history?clear") {
            m_history.clear();
            if (m_keepLibrary)
                writeFile(historyPath(), "");
            html = historyPage(m_history, static_cast<int64_t>(std::time(nullptr)));
        } else if (address == "about:history") {
            html = historyPage(m_history, static_cast<int64_t>(std::time(nullptr)));
        } else if (address == "about:bookmarks") {
            html = bookmarksPage(m_bookmarks);
        } else if (address.starts_with("about:downloads")) {
            // ?cancel=ID and ?show=ID come from the page's own links.
            auto id = [&](std::string_view key) {
                size_t at = address.find(key);
                return at == std::string::npos ? 0 : std::atoi(address.c_str() + at + key.size());
            };
            if (int cancel = id("cancel="))
                cancelDownload(cancel);
            if (Download* d = downloadById(id("show=")))
                showInFolder(*d);
            html = downloadsPage(downloadList());
            if (address != "about:downloads")
                return talon::Page::fromResponse(htmlResponse(html, *talon::net::URL::parse("about:downloads")), *m_fonts, viewport(),
                                                 talon::Page::Subresources::None);
        } else {
            return nullptr;
        }
        return talon::Page::fromResponse(htmlResponse(html, url), *m_fonts, viewport(), talon::Page::Subresources::None);
    }

    bool bookmarkable(const Tab& t) const { return t.page && t.page->url().scheme() != "about"; }

    void toggleBookmark()
    {
        Tab& t = tab();
        if (!bookmarkable(t))
            return;
        std::string url = t.page->url().serialize();
        if (m_bookmarks.contains(url)) {
            m_bookmarks.remove(url);
            t.status = "Bookmark removed";
        } else {
            m_bookmarks.add({ url, t.page->title() });
            t.status = "Bookmarked";
        }
        if (m_keepLibrary)
            writeFile(bookmarksPath(), m_bookmarks.serialize());
        m_dirty = true;
    }

    // --- Downloads -------------------------------------------------------------

    // If the tab's load turned into a download, it moves to the downloads
    // list (and keeps going); the tab keeps the page it had.
    bool adoptDownload(Tab& t)
    {
        std::shared_ptr<Download> download;
        {
            std::lock_guard lock(t.job->mutex);
            download = t.job->download;
        }
        if (!download)
            return false;
        bool finished = t.job->finished;
        m_downloads.push_back({ download, finished ? nullptr : std::move(t.job), finished ? std::jthread {} : std::move(t.jobThread) });
        t.job.reset();
        t.jobThread = {};
        t.status = finished ? "" : "Downloading " + download->name;
        bool shelfWasOpen = m_shelfOpen;
        m_shelfOpen = true;
        if (!t.page) // a new tab opened just for the download
            commitPage(t, builtinPage(*talon::net::URL::parse("about:downloads")), nullptr, -1);
        if (!shelfWasOpen)
            fit(tab()); // the page area got shorter
        refreshDownloadsPage();
        updateTitle();
        m_dirty = true;
        return true;
    }

    std::vector<Download*> downloadList() const
    {
        std::vector<Download*> list;
        for (const auto& entry : m_downloads)
            list.push_back(entry.download.get());
        return list;
    }

    // An open about:downloads page shows the new state.
    void refreshDownloadsPage()
    {
        for (auto& t : m_tabs) {
            if (t->page && t->page->url().serialize() == "about:downloads" && !t->job) {
                float scroll = t->scrollY;
                commitPage(*t, builtinPage(t->page->url()), nullptr, t->historyIndex);
                t->scrollY = std::min(scroll, maxScroll(*t));
            }
        }
    }

    Download* downloadById(int id)
    {
        for (auto& entry : m_downloads) {
            if (entry.download->id == id)
                return entry.download.get();
        }
        return nullptr;
    }

    void cancelDownload(int id)
    {
        for (auto& entry : m_downloads) {
            if (entry.download->id == id && entry.job)
                entry.thread.request_stop();
        }
    }

    void showInFolder(const Download& d)
    {
        std::string folder = "file://" + d.path.parent_path().string();
        SDL_OpenURL(folder.c_str());
    }

    int shelfHeight() const { return m_shelfOpen && !m_downloads.empty() ? kShelfHeight : 0; }

    void drawShelf()
    {
        m_shelfItems.clear();
        if (!shelfHeight())
            return;
        auto width = static_cast<float>(m_ui.width());
        float top = static_cast<float>(m_ui.height() - kShelfHeight);
        m_ui.fillRect(0, top, width, 1, m_theme.border);
        m_ui.fillRect(0, top + 1, width, kShelfHeight - 1, m_theme.toolbar);
        const auto& nameFont = uiFont(13);
        const auto& infoFont = uiFont(11);
        constexpr float kItemWidth = 250;
        float x = 8;
        for (size_t i = m_downloads.size(); i-- > 0 && x + kItemWidth < width - 40;) {
            Download& d = *m_downloads[i].download;
            Rect r { x, top + 5, kItemWidth, kShelfHeight - 10 };
            m_ui.fillRect(r.x, r.y, r.w, r.h, m_theme.tab);
            drawText(d.name, r.x + 10, r.y + 15, r.w - 20, m_theme.text, nameFont);
            drawText(d.status(), r.x + 10, r.y + 29, r.w - 20, d.state == Download::State::Failed ? Color { 200, 60, 50, 255 } : m_theme.mutedText, infoFont);
            if (d.state == Download::State::Running) {
                int64_t total = d.total;
                float fraction = total > 0 ? std::min(1.f, static_cast<float>(d.received.load()) / static_cast<float>(total)) : 0.3f;
                m_ui.fillRect(r.x, r.y + r.h - 3, r.w * fraction, 3, m_theme.focus);
            }
            m_shelfItems.push_back({ r, i });
            x += kItemWidth + 8;
        }
        m_shelfClose = { width - 34, top + 8, 26, 28 };
        float cx = m_shelfClose.x + 13, cy = m_shelfClose.y + 14;
        m_ui.drawLine(cx - 5, cy - 5, cx + 5, cy + 5, 1.5f, m_theme.icon);
        m_ui.drawLine(cx - 5, cy + 5, cx + 5, cy - 5, 1.5f, m_theme.icon);
    }

    bool shelfClicked(float x, float y)
    {
        if (!shelfHeight() || y < static_cast<float>(m_ui.height() - kShelfHeight))
            return false;
        if (m_shelfClose.contains(x, y)) {
            m_shelfOpen = false;
            fit(tab());
        } else {
            for (const auto& [rect, index] : m_shelfItems) {
                if (!rect.contains(x, y))
                    continue;
                Download& d = *m_downloads[index].download;
                if (d.state == Download::State::Done)
                    showInFolder(d);
                else
                    openTab("about:downloads", true);
            }
        }
        m_dirty = true;
        return true;
    }

    // --- Address bar suggestions ----------------------------------------------

    void updateSuggestions()
    {
        m_suggestionIndex = -1;
        bool typing = m_focus == Focus::Address && !m_address.selectAll && !m_address.text.empty();
        m_suggestions = typing ? suggest(m_bookmarks, m_history, m_address.text, 6) : std::vector<Suggestion> {};
        m_dirty = true;
    }

    void openSuggestion(size_t index)
    {
        std::string url = m_suggestions[index].url;
        m_suggestions.clear();
        setFocus(Focus::Page);
        navigate(tab(), url);
    }

    void drawSuggestions()
    {
        if (m_suggestions.empty())
            return;
        const Rect& f = m_addressField;
        m_suggestionBox = { f.x, f.y + f.h + 2, f.w, kSuggestionHeight * static_cast<float>(m_suggestions.size()) + 2 };
        const Rect& r = m_suggestionBox;
        m_ui.fillRect(r.x, r.y, r.w, r.h, m_theme.border);
        m_ui.fillRect(r.x + 1, r.y + 1, r.w - 2, r.h - 2, m_theme.field);
        const auto& titleFont = uiFont(14);
        const auto& urlFont = uiFont(12);
        for (size_t i = 0; i < m_suggestions.size(); ++i) {
            const Suggestion& s = m_suggestions[i];
            float y = r.y + 1 + kSuggestionHeight * static_cast<float>(i);
            if (static_cast<int>(i) == m_suggestionIndex)
                m_ui.fillRect(r.x + 1, y, r.w - 2, kSuggestionHeight, m_theme.selection);
            float x = r.x + 12;
            if (s.bookmarked) {
                drawStar(x + 6, y + kSuggestionHeight / 2, 6, true);
                x += 20;
            }
            drawText(s.title.empty() ? s.url : s.title, x, y + 17, r.w - (x - r.x) - 12, m_theme.text, titleFont);
            drawText(s.url, x, y + 33, r.w - (x - r.x) - 12, m_theme.mutedText, urlFont);
        }
    }

    void drawStar(float cx, float cy, float radius, bool filled)
    {
        std::vector<talon::gfx::Point> points;
        for (int i = 0; i < 10; ++i) {
            float angle = static_cast<float>(i) * 3.14159265f / 5 - 3.14159265f / 2;
            float r = i % 2 == 0 ? radius : radius * 0.45f;
            points.push_back({ cx + r * std::cos(angle), cy + r * std::sin(angle) });
        }
        if (filled) {
            m_ui.fillPolygon(points, { 240, 180, 20, 255 });
        } else {
            for (size_t i = 0; i < points.size(); ++i) {
                auto a = points[i], b = points[(i + 1) % points.size()];
                m_ui.drawLine(a.x, a.y, b.x, b.y, 1.3f, m_theme.icon);
            }
        }
    }

    std::unique_ptr<talon::Page> errorPage(const talon::net::URL& url, const std::string& error)
    {
        std::string html = "<title>Can't open page</title>"
                           "<body style='font-family:sans-serif;max-width:640px;margin:80px auto'>"
                           "<h1 style='color:#b3261e'>Can't open this page</h1><p>"
            + escapeHtml(error) + "</p><p style='color:#666'>" + escapeHtml(url.serialize()) + "</p>";
        return talon::Page::fromResponse(htmlResponse(html, url), *m_fonts, viewport(), talon::Page::Subresources::None);
    }

    void navigate(Tab& t, const std::string& input)
    {
        auto url = urlFromUserInput(input, m_config.searchUrl);
        if (!url) {
            t.status = "Not a valid address: " + input;
            m_dirty = true;
            return;
        }
        load(t, *url, -1);
    }

    // Starts loading `url` in the background; the tab's current page stays
    // interactive until the new one is ready.
    void load(Tab& t, const talon::net::URL& url, int historyTarget)
    {
        talon::net::Request request;
        request.url = url;
        load(t, request, historyTarget);
    }

    void load(Tab& t, const talon::net::Request& request, int historyTarget)
    {
        const talon::net::URL& url = request.url;
        retireJob(t);
        if (&t == &tab())
            closeSelect();
        if (auto page = builtinPage(url)) {
            commitPage(t, std::move(page), nullptr, historyTarget);
            return;
        }
        auto job = std::make_shared<LoadJob>();
        job->request = request;
        job->url = url;
        job->historyTarget = historyTarget;
        job->revalidate = m_reloading;
        job->cache = m_cache.get();
        talon::layout::Viewport size = viewport();
        size.width /= t.zoom; // the page is laid out in CSS px
        size.height /= t.zoom;
        Uint32 eventType = m_loadEvent;
        talon::net::CookieJar* cookies = m_config.cookies ? &m_cookies : nullptr;
        std::filesystem::path downloadDir = downloadDirectory(m_config.downloadDir);
        int downloadId = ++m_downloadCounter;
        t.jobThread = std::jthread([job, size, eventType, cookies, downloadDir, downloadId](std::stop_token stop) {
            runLoadJob(*job, size, eventType, cookies, downloadDir, downloadId, stop);
        });
        t.job = std::move(job);
        t.status = "Loading " + url.serialize() + " ...";
        if (!m_tabs.empty() && &t == &tab())
            updateTitle();
        m_dirty = true;
    }

    // Cancels a tab's load without waiting: the thread notices within ~100 ms
    // and is joined once it has finished.
    void retireJob(Tab& t)
    {
        if (!t.job || adoptDownload(t))
            return;
        t.jobThread.request_stop();
        m_retired.push_back({ std::move(t.job), std::move(t.jobThread) });
        t.job.reset();
        t.status.clear();
        m_dirty = true;
    }

    void stopLoading(Tab& t)
    {
        retireJob(t);
        updateTitle();
    }

    void reapRetired()
    {
        std::erase_if(m_retired, [](const RetiredLoad& r) { return r.job->finished.load(); });
    }

    Tab* tabForJob(const void* job)
    {
        for (auto& t : m_tabs) {
            if (t->job.get() == job)
                return t.get();
        }
        return nullptr;
    }

    void onLoadEvent(const void* jobPointer)
    {
        reapRetired();
        for (auto& entry : m_downloads) { // progress of a download
            if (entry.job.get() == jobPointer) {
                if (entry.job->finished) {
                    entry.thread = {};
                    entry.job.reset();
                    for (auto& t : m_tabs) { // "Downloading x" is over
                        if (t->status == "Downloading " + entry.download->name)
                            t->status.clear();
                    }
                    refreshDownloadsPage();
                }
                m_dirty = true;
                return;
            }
        }
        Tab* t = tabForJob(jobPointer);
        if (!t)
            return; // a cancelled load
        if (adoptDownload(*t))
            return;
        LoadJob& job = *t->job;

        bool commitNow = false, haveImages = false;
        std::unique_ptr<talon::Page> page;
        std::unique_ptr<talon::layout::FontProvider> fonts;
        std::string error;
        talon::Page::ImageMap images;
        {
            std::lock_guard lock(job.mutex);
            if (job.pageReady && !job.committed) {
                commitNow = true;
                job.committed = true;
                page = std::move(job.page);
                fonts = std::move(job.fonts);
                error = job.error;
            }
            if (job.imagesReady && !job.imagesTaken) {
                haveImages = true;
                job.imagesTaken = true;
                images = std::move(job.images);
            }
        }
        if (commitNow) {
            if (page)
                commitPage(*t, std::move(page), std::move(fonts), job.historyTarget);
            else
                commitPage(*t, errorPage(job.url, error), nullptr, job.historyTarget);
            t->status = job.pendingImages ? "Loading " + std::to_string(job.pendingImages) + " images ..." : "";
        }
        if (haveImages && t->page && !images.empty()) {
            t->page->addImages(std::move(images));
            if (t == &tab()) {
                m_findDirty = true;
                scrollTo(t->scrollY); // the page may have changed height
            }
        }
        if (job.finished) {
            t->jobThread = {}; // joins: the thread has already finished its work
            t->job.reset();
            t->status.clear();
        }
        updateTitle();
        m_dirty = true;
    }

    void commitPage(Tab& t, std::unique_ptr<talon::Page> page, std::unique_ptr<talon::layout::FontProvider> fonts, int historyTarget)
    {
        // The old page uses the old fonts, so it goes first.
        t.page = std::move(page);
        t.pageFonts = std::move(fonts);
        fit(t);
        Uint32 fetchEvent = m_fetchEvent;
        t.page->setFetchWake([fetchEvent] { // from a request's thread: wake the event loop
            SDL_Event wake {};
            wake.type = fetchEvent;
            SDL_PushEvent(&wake);
        });
        if (t.page->deliverFetches() > 0) // finished after loading, before the page was shown
            t.page->afterScripts();
        if (auto navigation = t.page->takeNavigation()) { // a JavaScript redirect while loading
            load(t, *navigation, historyTarget);
            return;
        }
        if (historyTarget < 0 && m_config.history && t.page->url().scheme() != "about") {
            Visit visit { static_cast<int64_t>(std::time(nullptr)), t.page->url().serialize(), t.page->title() };
            if (m_keepLibrary)
                appendFile(historyPath(), History::line(visit));
            m_history.add(std::move(visit));
        }
        if (historyTarget < 0) {
            t.history.resize(static_cast<size_t>(t.historyIndex + 1));
            t.history.push_back(t.page->url());
            t.historyIndex = static_cast<int>(t.history.size()) - 1;
        } else {
            t.historyIndex = historyTarget;
            t.history[static_cast<size_t>(historyTarget)] = t.page->url();
        }
        t.scrollY = 0;
        if (t.page->url().fragment())
            scrollToFragment(t, *t.page->url().fragment());
        if (!m_tabs.empty() && &t == &tab()) {
            m_findDirty = true;
            updateTitle();
        }
        m_dirty = true;
    }

    void goBack(Tab& t)
    {
        if (t.historyIndex > 0)
            load(t, t.history[static_cast<size_t>(t.historyIndex - 1)], t.historyIndex - 1);
    }

    void goForward(Tab& t)
    {
        if (t.historyIndex + 1 < static_cast<int>(t.history.size()))
            load(t, t.history[static_cast<size_t>(t.historyIndex + 1)], t.historyIndex + 1);
    }

    void reload(Tab& t)
    {
        if (!t.page)
            return;
        m_reloading = true;
        load(t, t.page->url(), t.historyIndex);
        m_reloading = false;
    }

    void followLink(const talon::net::URL& url, bool inNewTab)
    {
        if (inNewTab) {
            openUrlInTab(url, false);
            return;
        }
        Tab& t = tab();
        // Same page, different #fragment: just scroll.
        if (t.page && url.serialize(false) == t.page->url().serialize(false) && url.fragment()) {
            t.history.resize(static_cast<size_t>(t.historyIndex + 1));
            t.history.push_back(url);
            t.historyIndex = static_cast<int>(t.history.size()) - 1;
            scrollToFragment(t, *url.fragment());
            return;
        }
        load(t, url, -1);
    }

    void scrollToFragment(Tab& t, const std::string& fragment)
    {
        if (auto y = t.page->anchorPosition(talon::net::percentDecode(fragment))) {
            t.scrollY = std::clamp(*y, 0.f, maxScroll(t));
            m_dirty = true;
        }
    }

    std::string tabTitle(const Tab& t) const
    {
        if (t.page && !t.page->title().empty())
            return t.page->title();
        if (t.page) {
            std::string url = t.page->url().serialize();
            if (url == "about:home")
                return "New Tab";
            return t.page->url().host().empty() ? url : t.page->url().host();
        }
        return t.job ? "Loading..." : "New Tab";
    }

    void updateTitle()
    {
        std::string title = tabTitle(tab()) + " - Vireo";
        SDL_SetWindowTitle(m_window, title.c_str());
    }

    // --- Scrolling ----------------------------------------------------------

    float maxScroll(const Tab& t) const
    {
        if (!t.page)
            return 0;
        return std::max(0.f, t.page->contentHeight() - viewport().height);
    }

    void scrollTo(float y)
    {
        Tab& t = tab();
        float clamped = std::clamp(y, 0.f, maxScroll(t));
        if (clamped != t.scrollY) {
            t.scrollY = clamped;
            m_dirty = true;
        }
        if (t.page)
            t.page->setScrollPosition(t.scrollY / t.zoom); // window.scrollY, in CSS px
    }

    void scrollBy(float dy) { scrollTo(tab().scrollY + dy); }

    // --- Focus and fields ---------------------------------------------------

    // Page: keys scroll. Control: a form field on the page has focus.
    enum class Focus { Page, Control, Address, Find };

    void setFocus(Focus focus)
    {
        if (focus != Focus::Control && m_focus == Focus::Control && !m_tabs.empty() && tab().page)
            tab().page->blur();
        m_focus = focus;
        if (focus != Focus::Address)
            m_suggestions.clear();
        bool wantsText = focus == Focus::Address || focus == Focus::Find
            || (focus == Focus::Control && tab().page && tab().page->focusedControlTakesText());
        if (wantsText)
            SDL_StartTextInput(m_window);
        else
            SDL_StopTextInput(m_window);
        m_dirty = true;
    }

    // --- Form interaction -----------------------------------------------------

    // Acts on what a click or key did to a form on the page.
    void applyInteraction(const talon::Page::Interaction& result)
    {
        using Effect = talon::Page::FormEffect;
        Tab& t = tab();
        switch (result.effect) {
        case Effect::None:
            break;
        case Effect::Changed:
            setFocus(t.page && t.page->focusedControl() ? Focus::Control : Focus::Page);
            break;
        case Effect::Submit:
            if (result.request) {
                if (result.newTab) {
                    auto& newTab = this->newTab();
                    load(newTab, *result.request, -1);
                } else {
                    setFocus(Focus::Page);
                    load(t, *result.request, -1);
                }
            }
            break;
        case Effect::OpenSelect:
            setFocus(Focus::Control);
            openSelect(*result.select);
            break;
        }
        afterPageScripts(t);
        m_dirty = true;
    }

    // After scripts ran (an event, a timer, loading): redraw if they changed
    // the page, and do what they asked (navigate, scroll).
    void afterPageScripts(Tab& t)
    {
        if (!t.page)
            return;
        bool active = !m_tabs.empty() && &t == &tab();
        if (t.page->afterScripts() && active) {
            m_findDirty = true;
            scrollTo(t.scrollY); // the page may have changed height
            updateTitle();
            m_dirty = true;
        }
        if (auto y = t.page->takeScrollRequest(); y && active)
            scrollTo(*y * t.zoom);
        if (auto navigation = t.page->takeNavigation())
            load(t, *navigation, -1);
    }

    // Runs page timers: the active tab's when they're due, background tabs'
    // at most once a second (they can't be seen, so they get little CPU).
    void runPageTimers()
    {
        auto now = std::chrono::steady_clock::now();
        bool background = now - m_lastBackgroundTimers >= std::chrono::seconds(1);
        if (background)
            m_lastBackgroundTimers = now;
        for (size_t i = 0; i < m_tabs.size(); ++i) {
            Tab& t = *m_tabs[i];
            if (!t.page || t.loading())
                continue;
            bool active = i == m_active;
            if (!active && !background)
                continue;
            auto next = t.page->nextTimer();
            if (next && *next <= 1 && t.page->runTimers() > 0)
                afterPageScripts(t);
        }
    }

    // How long the event loop may sleep before a timer needs running (ms).
    std::optional<double> timerWait()
    {
        std::optional<double> wait;
        for (size_t i = 0; i < m_tabs.size(); ++i) {
            Tab& t = *m_tabs[i];
            if (!t.page || t.loading())
                continue;
            auto next = t.page->nextTimer();
            if (!next)
                continue;
            double ms = i == m_active ? std::max(*next, 4.0) : 1000.0;
            wait = wait ? std::min(*wait, ms) : ms;
        }
        return wait;
    }

    void revealFocusedControl()
    {
        Tab& t = tab();
        const auto* control = t.page ? t.page->focusedControl() : nullptr;
        auto rect = control ? t.page->elementRect(*control) : std::nullopt;
        if (!rect)
            return;
        float view = viewport().height;
        if (rect->y < t.scrollY || rect->bottom() > t.scrollY + view)
            scrollTo(rect->y - view / 3);
    }

    struct SelectPopup {
        const talon::dom::Element* element = nullptr;
        std::vector<std::string> options;
        Rect rect; // screen coordinates
        int hover = -1;
    };
    static constexpr float kOptionHeight = 24;

    void openSelect(const talon::dom::Element& select)
    {
        Tab& t = tab();
        auto rect = t.page->elementRect(select);
        if (!rect)
            return;
        m_select = SelectPopup {};
        m_select.element = &select;
        m_select.options = t.page->selectOptions(select);
        m_select.hover = t.page->selectedIndex(select);
        const auto& font = uiFont(13);
        float width = rect->width;
        for (const auto& option : m_select.options)
            width = std::max(width, font.measure(option) + 24);
        float height = kOptionHeight * static_cast<float>(m_select.options.size()) + 2;
        float top = pageTop() + rect->y - t.scrollY + rect->height;
        if (top + height > pageBottom() && pageTop() + rect->y - t.scrollY - height > pageTop())
            top = pageTop() + rect->y - t.scrollY - height; // open upwards if there's no room below
        m_select.rect = { rect->x, top, width, height };
        m_selectOpen = true;
    }

    void closeSelect()
    {
        if (m_selectOpen) {
            m_selectOpen = false;
            m_dirty = true;
        }
    }

    void chooseSelected(int index)
    {
        if (index >= 0 && tab().page)
            tab().page->chooseOption(*m_select.element, index);
        closeSelect();
    }

    void focusAddress()
    {
        m_address.set(displayUrl());
        setFocus(Focus::Address);
    }

    std::string displayUrl() const
    {
        if (!tab().page)
            return tab().job ? tab().job->url.serialize() : std::string {};
        std::string url = tab().page->url().serialize();
        return url == "about:home" ? std::string {} : url;
    }

    // --- Find in page -------------------------------------------------------

    void openFind()
    {
        bool wasOpen = m_findOpen;
        m_findOpen = true;
        m_find.selectAll = true;
        m_find.caret = m_find.text.size();
        setFocus(Focus::Find);
        if (!wasOpen) {
            if (tab().page)
                fit(tab()); // the page area got shorter
            m_findDirty = true;
        }
        m_dirty = true;
    }

    void closeFind()
    {
        if (!m_findOpen)
            return;
        m_findOpen = false;
        m_matches.clear();
        m_matchIndex = -1;
        setFocus(Focus::Page);
        if (tab().page)
            fit(tab());
        m_dirty = true;
    }

    void updateMatches(bool reveal)
    {
        m_findDirty = false;
        m_matches.clear();
        m_matchIndex = -1;
        if (!m_findOpen || !tab().page || m_find.text.empty())
            return;
        m_matches = tab().page->findText(m_find.text);
        if (m_matches.empty())
            return;
        // Start at the first match on or below the current scroll position.
        m_matchIndex = 0;
        for (size_t i = 0; i < m_matches.size(); ++i) {
            if (m_matches[i].fixed || m_matches[i].rect.y >= tab().scrollY) {
                m_matchIndex = static_cast<int>(i);
                break;
            }
        }
        if (reveal)
            revealMatch();
    }

    void stepMatch(int direction)
    {
        if (m_findDirty)
            updateMatches(false);
        if (m_matches.empty())
            return;
        int n = static_cast<int>(m_matches.size());
        m_matchIndex = ((m_matchIndex + direction) % n + n) % n;
        revealMatch();
        m_dirty = true;
    }

    void revealMatch()
    {
        if (m_matchIndex < 0)
            return;
        const auto& match = m_matches[static_cast<size_t>(m_matchIndex)];
        if (match.fixed)
            return;
        float view = viewport().height;
        float y = match.rect.y;
        if (y < tab().scrollY + 20 || y + match.rect.height > tab().scrollY + view - 20)
            scrollTo(y - view / 3);
    }

    // --- Events -------------------------------------------------------------

    bool handle(const SDL_Event& event)
    {
        if (event.type == m_loadEvent) {
            onLoadEvent(event.user.data1);
            return true;
        }
        if (event.type == m_fetchEvent) { // a script's request finished
            for (auto& t : m_tabs) {
                if (t->page && t->page->deliverFetches() > 0)
                    afterPageScripts(*t);
            }
            return true;
        }
        switch (event.type) {
        case SDL_EVENT_QUIT:
            return false;
        case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED: {
            updateScale();
            int w = 0, h = 0;
            SDL_GetWindowSizeInPixels(m_window, &w, &h);
            resize(w, h);
            break;
        }
        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
            resize(event.window.data1, event.window.data2);
            break;
        case SDL_EVENT_WINDOW_EXPOSED:
            m_dirty = true;
            break;
        case SDL_EVENT_MOUSE_WHEEL: {
            closeSelect();
            float y = event.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -event.wheel.y : event.wheel.y;
            if (SDL_GetModState() & SDL_KMOD_CTRL)
                zoomBy(y > 0 ? 1 : y < 0 ? -1 : 0);
            else
                scrollBy(-y * m_config.scrollStep);
            break;
        }
        case SDL_EVENT_MOUSE_MOTION:
            mouseMoved(event.motion.x * m_mouseFactor, event.motion.y * m_mouseFactor);
            break;
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
            return mousePressed(event.button.button, event.button.x * m_mouseFactor, event.button.y * m_mouseFactor, event.button.clicks);
        case SDL_EVENT_MOUSE_BUTTON_UP:
            if (event.button.button == SDL_BUTTON_LEFT)
                m_selecting = false;
            break;
        case SDL_EVENT_TEXT_INPUT:
            if (m_focus == Focus::Address) {
                m_address.insert(event.text.text);
                updateSuggestions();
                m_dirty = true;
            } else if (m_focus == Focus::Find) {
                m_find.insert(event.text.text);
                updateMatches(true);
                m_dirty = true;
            } else if (m_focus == Focus::Control && tab().page) {
                applyInteraction(tab().page->typeText(event.text.text));
            }
            break;
        case SDL_EVENT_KEY_DOWN:
            return keyPressed(event.key.key, event.key.mod);
        default:
            break;
        }
        return true;
    }

    bool keyPressed(SDL_Keycode key, SDL_Keymod mod)
    {
        bool ctrl = mod & SDL_KMOD_CTRL;
        bool alt = mod & SDL_KMOD_ALT;
        bool shift = mod & SDL_KMOD_SHIFT;
        Tab& t = tab();

        // Shortcuts that work everywhere.
        if (ctrl && key == SDLK_Q)
            return false;
        if (ctrl && key == SDLK_W)
            return closeTab(m_active);
        if (ctrl && key == SDLK_T) {
            if (shift) {
                if (!m_closedTabs.empty()) {
                    std::string url = m_closedTabs.back();
                    m_closedTabs.pop_back();
                    openTab(url, true);
                }
            } else {
                openTab(m_config.homepage, true);
                focusAddress();
            }
            return true;
        }
        if (ctrl && (key == SDLK_TAB || key == SDLK_PAGEDOWN || key == SDLK_PAGEUP)) {
            int direction = (key == SDLK_PAGEUP || (key == SDLK_TAB && shift)) ? -1 : 1;
            int n = static_cast<int>(m_tabs.size());
            selectTab(static_cast<size_t>(((static_cast<int>(m_active) + direction) % n + n) % n));
            return true;
        }
        if (ctrl && key >= SDLK_1 && key <= SDLK_9) {
            size_t index = key == SDLK_9 ? m_tabs.size() - 1 : static_cast<size_t>(key - SDLK_1);
            selectTab(std::min(index, m_tabs.size() - 1));
            return true;
        }
        if ((ctrl && key == SDLK_L) || key == SDLK_F6) {
            focusAddress();
            return true;
        }
        if (ctrl && key == SDLK_D) {
            toggleBookmark();
            return true;
        }
        if (ctrl && key == SDLK_J) {
            openTab("about:downloads", true);
            return true;
        }
        if (ctrl && key == SDLK_H) {
            openTab("about:history", true);
            return true;
        }
        if (ctrl && shift && key == SDLK_O) {
            openTab("about:bookmarks", true);
            return true;
        }
        if (ctrl && (key == SDLK_EQUALS || key == SDLK_PLUS || key == SDLK_KP_PLUS)) {
            zoomBy(1);
            return true;
        }
        if (ctrl && (key == SDLK_MINUS || key == SDLK_KP_MINUS)) {
            zoomBy(-1);
            return true;
        }
        if (ctrl && (key == SDLK_0 || key == SDLK_KP_0)) {
            zoomBy(0);
            return true;
        }
        if (ctrl && key == SDLK_F) {
            openFind();
            return true;
        }
        if (key == SDLK_F3 || (ctrl && key == SDLK_G)) {
            if (!m_findOpen)
                openFind();
            else
                stepMatch(shift ? -1 : 1);
            return true;
        }
        if (key == SDLK_F5 || (ctrl && key == SDLK_R)) {
            reload(t);
            return true;
        }
        if (alt && key == SDLK_LEFT) {
            goBack(t);
            return true;
        }
        if (alt && key == SDLK_RIGHT) {
            goForward(t);
            return true;
        }

        if (m_focus == Focus::Address) {
            int n = static_cast<int>(m_suggestions.size());
            if ((key == SDLK_RETURN || key == SDLK_KP_ENTER) && m_suggestionIndex >= 0 && m_suggestionIndex < n) {
                openSuggestion(static_cast<size_t>(m_suggestionIndex));
            } else if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
                std::string input = m_address.text;
                setFocus(Focus::Page);
                navigate(t, input);
            } else if (key == SDLK_DOWN && n > 0) {
                m_suggestionIndex = std::min(n - 1, m_suggestionIndex + 1);
            } else if (key == SDLK_UP && n > 0) {
                m_suggestionIndex = std::max(-1, m_suggestionIndex - 1);
            } else if (key == SDLK_ESCAPE) {
                if (!m_suggestions.empty())
                    m_suggestions.clear();
                else
                    setFocus(Focus::Page);
            } else {
                std::string before = m_address.text;
                m_address.key(key, ctrl);
                if (m_address.text != before)
                    updateSuggestions();
            }
            m_dirty = true;
            return true;
        }
        if (m_selectOpen) {
            int n = static_cast<int>(m_select.options.size());
            if (key == SDLK_DOWN && n > 0)
                m_select.hover = std::min(n - 1, m_select.hover + 1);
            else if (key == SDLK_UP && n > 0)
                m_select.hover = std::max(0, m_select.hover - 1);
            else if (key == SDLK_RETURN || key == SDLK_KP_ENTER || key == SDLK_SPACE)
                chooseSelected(m_select.hover);
            else if (key == SDLK_ESCAPE || key == SDLK_TAB)
                closeSelect();
            m_dirty = true;
            return true;
        }
        if (key == SDLK_TAB && (m_focus == Focus::Page || m_focus == Focus::Control) && t.page) {
            if (t.page->focusNextControl(!shift)) {
                setFocus(Focus::Control);
                revealFocusedControl();
            }
            m_dirty = true;
            return true;
        }
        if (m_focus == Focus::Control && t.page) {
            using EditKey = talon::Page::EditKey;
            std::optional<EditKey> edit;
            switch (key) {
            case SDLK_BACKSPACE: edit = EditKey::Backspace; break;
            case SDLK_DELETE: edit = EditKey::Delete; break;
            case SDLK_LEFT: edit = EditKey::Left; break;
            case SDLK_RIGHT: edit = EditKey::Right; break;
            case SDLK_HOME: edit = EditKey::Home; break;
            case SDLK_END: edit = EditKey::End; break;
            case SDLK_RETURN:
            case SDLK_KP_ENTER: edit = EditKey::Enter; break;
            case SDLK_UP: edit = EditKey::Up; break;
            case SDLK_DOWN: edit = EditKey::Down; break;
            case SDLK_SPACE:
                // In text fields the space arrives as text input instead.
                if (!t.page->focusedControlTakesText())
                    edit = EditKey::Space;
                break;
            case SDLK_ESCAPE:
                setFocus(Focus::Page);
                return true;
            default:
                break;
            }
            if (ctrl && key == SDLK_V && t.page->focusedControlTakesText()) {
                if (char* clip = SDL_GetClipboardText()) {
                    applyInteraction(t.page->typeText(clip));
                    SDL_free(clip);
                }
                return true;
            }
            if (edit)
                applyInteraction(t.page->editKey(*edit));
            return true;
        }
        if (m_focus == Focus::Find) {
            if (key == SDLK_RETURN || key == SDLK_KP_ENTER)
                stepMatch(shift ? -1 : 1);
            else if (key == SDLK_ESCAPE)
                closeFind();
            else if (m_find.key(key, ctrl))
                updateMatches(true);
            m_dirty = true;
            return true;
        }

        if (t.page && ctrl && key == SDLK_C) {
            if (std::string text = t.page->selectedText(); !text.empty())
                SDL_SetClipboardText(text.c_str());
            return true;
        }
        if (t.page && ctrl && key == SDLK_A) {
            t.page->selectAll();
            m_dirty = true;
            return true;
        }
        if (t.page && key == SDLK_ESCAPE && t.page->hasSelection()) {
            t.page->clearSelection();
            m_dirty = true;
            return true;
        }

        float page = viewport().height * 0.9f;
        switch (key) {
        case SDLK_DOWN: scrollBy(m_config.scrollStep); break;
        case SDLK_UP: scrollBy(-m_config.scrollStep); break;
        case SDLK_PAGEDOWN: scrollBy(page); break;
        case SDLK_PAGEUP: scrollBy(-page); break;
        case SDLK_SPACE: scrollBy(shift ? -page : page); break;
        case SDLK_HOME: scrollTo(0); break;
        case SDLK_END: scrollTo(maxScroll(t)); break;
        case SDLK_BACKSPACE: goBack(t); break;
        case SDLK_ESCAPE:
            if (m_findOpen)
                closeFind();
            else
                stopLoading(t);
            break;
        default: break;
        }
        return true;
    }

    float pageTop() const { return static_cast<float>(kChromeHeight); }
    float pageBottom() const { return static_cast<float>(m_ui.height() - (m_findOpen ? kFindBarHeight : 0) - shelfHeight()); }

    std::optional<talon::net::URL> linkAt(float x, float y) const
    {
        if (!tab().page || y < pageTop() || y >= pageBottom())
            return std::nullopt;
        return tab().page->linkAt(x, y - pageTop() + tab().scrollY, tab().scrollY);
    }

    void mouseMoved(float x, float y)
    {
        if (m_selecting && tab().page) {
            Tab& t = tab();
            float clampedY = std::clamp(y, pageTop(), pageBottom() - 1);
            if (auto at = t.page->textPositionAt(x, clampedY - pageTop() + t.scrollY, t.scrollY)) {
                t.page->setSelection(m_selectionAnchor, *at);
                m_dirty = true;
            }
            SDL_SetCursor(m_textCursor);
            return;
        }
        std::string hover;
        SDL_Cursor* cursor = m_arrowCursor;
        if (m_selectOpen) {
            int option = m_select.rect.contains(x, y) ? static_cast<int>((y - m_select.rect.y - 1) / kOptionHeight) : m_select.hover;
            if (option != m_select.hover) {
                m_select.hover = option;
                m_dirty = true;
            }
        } else if (auto link = linkAt(x, y)) {
            hover = link->serialize();
            cursor = m_handCursor;
        } else if (m_addressField.contains(x, y) || (m_findOpen && m_findField.contains(x, y))) {
            cursor = m_textCursor;
        } else if (tab().page && y >= pageTop() && y < pageBottom()
                   && tab().page->isTextControlAt(x, y - pageTop() + tab().scrollY, tab().scrollY)) {
            cursor = m_textCursor;
        }
        SDL_SetCursor(cursor);
        if (Tab& t = tab(); t.page && !m_selectOpen) {
            bool inside = y >= pageTop() && y < pageBottom();
            if (t.page->hover(inside ? x : -1, y - pageTop() + t.scrollY, t.scrollY))
                m_dirty = true;
        }
        if (hover != m_hoverLink) {
            m_hoverLink = hover;
            m_dirty = true;
        }
    }

    bool mousePressed(uint8_t button, float x, float y, int clicks = 1)
    {
        Tab& t = tab();
        if (button == SDL_BUTTON_X1) {
            goBack(t);
            return true;
        }
        if (button == SDL_BUTTON_X2) {
            goForward(t);
            return true;
        }
        bool ctrl = SDL_GetModState() & SDL_KMOD_CTRL;

        if (m_selectOpen) {
            if (button == SDL_BUTTON_LEFT && m_select.rect.contains(x, y))
                chooseSelected(static_cast<int>((y - m_select.rect.y - 1) / kOptionHeight));
            else
                closeSelect();
            return true;
        }

        if (!m_suggestions.empty()) {
            if (button == SDL_BUTTON_LEFT && m_suggestionBox.contains(x, y)) {
                auto index = static_cast<size_t>((y - m_suggestionBox.y - 1) / kSuggestionHeight);
                if (index < m_suggestions.size())
                    openSuggestion(index);
                return true;
            }
            if (!m_addressField.contains(x, y))
                m_suggestions.clear();
        }

        if (button == SDL_BUTTON_LEFT && shelfClicked(x, y))
            return true;

        // Tab strip: click selects, middle-click or the x closes, + opens.
        if (y < kTabStripHeight) {
            for (size_t i = 0; i < m_tabRects.size(); ++i) {
                if (!m_tabRects[i].contains(x, y))
                    continue;
                if (button == SDL_BUTTON_MIDDLE || (button == SDL_BUTTON_LEFT && m_closeRects[i].contains(x, y)))
                    return closeTab(i);
                if (button == SDL_BUTTON_LEFT)
                    selectTab(i);
                return true;
            }
            if (button == SDL_BUTTON_LEFT && m_newTabButton.contains(x, y)) {
                openTab(m_config.homepage, true);
                focusAddress();
            }
            return true;
        }
        if (button == SDL_BUTTON_MIDDLE) {
            if (auto link = linkAt(x, y))
                followLink(*link, true);
            return true;
        }
        if (button != SDL_BUTTON_LEFT)
            return true;

        // Toolbar
        if (y < kChromeHeight) {
            if (m_backButton.contains(x, y))
                goBack(t);
            else if (m_forwardButton.contains(x, y))
                goForward(t);
            else if (m_reloadButton.contains(x, y))
                t.loading() ? stopLoading(t) : reload(t);
            else if (m_starButton.contains(x, y))
                toggleBookmark();
            else if (m_addressField.contains(x, y))
                focusAddress();
            return true;
        }

        // Find bar
        if (m_findOpen && y >= pageBottom()) {
            if (m_findField.contains(x, y))
                setFocus(Focus::Find);
            else if (m_findPrevButton.contains(x, y))
                stepMatch(-1);
            else if (m_findNextButton.contains(x, y))
                stepMatch(1);
            else if (m_findCloseButton.contains(x, y))
                closeFind();
            return true;
        }

        if (t.page && y >= pageTop()) {
            auto result = t.page->click(x, y - pageTop() + t.scrollY, t.scrollY);
            if (result.prevented) { // a script handled the click
                afterPageScripts(t);
                m_dirty = true;
                return true;
            }
            afterPageScripts(t); // click listeners may have changed the page
            if (!t.page || t.loading())
                return true;
            if (result.effect != talon::Page::FormEffect::None) {
                applyInteraction(result);
                return true;
            }
        }
        setFocus(Focus::Page);
        if (auto link = linkAt(x, y)) {
            followLink(*link, ctrl);
            return true;
        }
        // Text selection: drag to select, double-click for a word.
        if (t.page && y >= pageTop() && y < pageBottom()) {
            float pageY = y - pageTop() + t.scrollY;
            t.page->clearSelection();
            if (clicks >= 2) {
                t.page->selectWordAt(x, pageY, t.scrollY);
            } else if (auto at = t.page->textPositionAt(x, pageY, t.scrollY)) {
                m_selectionAnchor = *at;
                m_selecting = true;
            }
            m_dirty = true;
        }
        return true;
    }

    // --- Drawing ------------------------------------------------------------

    void resize(int width, int height)
    {
        width = std::max(width, 320);
        height = std::max(height, kChromeHeight + kFindBarHeight + 50);
        if (m_texture)
            SDL_DestroyTexture(m_texture);
        m_texture = SDL_CreateTexture(m_renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, width, height);
        m_canvas.resize(width, height);
        for (auto& t : m_tabs) {
            if (t->page)
                fit(*t);
        }
        if (!m_tabs.empty())
            scrollTo(tab().scrollY);
        m_findDirty = true;
        m_dirty = true;
    }

    UiFont uiFont(float size) const { return { m_fonts->font({ "sans-serif", size * m_scale, 400, false }), m_scale }; }

    // Draws `text`, cut to `width` with "..." when it doesn't fit.
    void drawText(std::string_view text, float x, float baseline, float width, Color color, const UiFont& font)
    {
        std::string shown(text);
        if (font.measure(shown) > width) {
            while (!shown.empty() && font.measure(shown + "...") > width) {
                shown.pop_back();
                while (!shown.empty() && (static_cast<unsigned char>(shown.back()) & 0xC0) == 0x80)
                    shown.pop_back(); // don't cut a UTF-8 character in half
                if (!shown.empty() && static_cast<unsigned char>(shown.back()) >= 0xC0)
                    shown.pop_back();
            }
            shown += "...";
        }
        font.draw(m_ui, shown, x, baseline, color);
    }

    void render()
    {
        m_dirty = false;
        int width = m_ui.width();
        Tab& t = tab();
        if (m_findDirty)
            updateMatches(false);

        // Page
        int top = kChromeHeight;
        int bottom = static_cast<int>(pageBottom());
        m_ui.setClip(0, top, width, bottom - top);
        Color background = t.page ? t.page->displayList().background : Color { 255, 255, 255, 255 };
        m_ui.fillRect(0, static_cast<float>(top), static_cast<float>(width), static_cast<float>(bottom - top), background);
        if (t.page) {
            talon::paint::rasterize(t.page->displayList(), m_canvas, 0, (static_cast<float>(top) - t.scrollY) * m_scale, static_cast<float>(top) * m_scale);
            drawMatches();
            for (const auto& r : t.page->selectionRects()) {
                float ry = r.rect.y + pageTop() - (r.fixed ? 0 : t.scrollY);
                m_ui.fillRect(r.rect.x, ry, r.rect.width, r.rect.height, m_theme.pageSelection);
            }
        }
        drawScrollbar();
        drawStatus();
        if (m_selectOpen)
            drawSelect();
        m_ui.resetClip();
        drawTabStrip();
        drawToolbar();
        if (m_findOpen)
            drawFindBar();
        drawShelf();
        drawSuggestions();

        SDL_UpdateTexture(m_texture, nullptr, m_canvas.pixels(), m_canvas.width() * 4);
        present();
    }

    // Only the tabs and toolbar (the loading animation): the page isn't
    // drawn again, which keeps loading light on the CPU.
    void renderChrome()
    {
        if (!m_suggestions.empty()) { // the dropdown lies over the page
            render();
            return;
        }
        drawTabStrip();
        drawToolbar();
        int rows = std::min(m_canvas.height(), static_cast<int>(std::ceil(static_cast<float>(kChromeHeight) * m_scale)));
        SDL_Rect area { 0, 0, m_canvas.width(), rows };
        SDL_UpdateTexture(m_texture, &area, m_canvas.pixels(), m_canvas.width() * 4);
        present();
    }

    void present()
    {
        SDL_RenderClear(m_renderer);
        SDL_RenderTexture(m_renderer, m_texture, nullptr, nullptr);
        SDL_RenderPresent(m_renderer);
    }

    void drawMatches()
    {
        for (size_t i = 0; i < m_matches.size(); ++i) {
            const auto& m = m_matches[i];
            float y = m.rect.y + pageTop() - (m.fixed ? 0 : tab().scrollY);
            Color color = static_cast<int>(i) == m_matchIndex ? m_theme.findCurrent : m_theme.findMatch;
            m_ui.fillRect(m.rect.x - 1, y, m.rect.width + 2, m.rect.height, color);
        }
    }

    void drawSelect()
    {
        const Rect& r = m_select.rect;
        m_ui.fillRect(r.x, r.y, r.w, r.h, m_theme.border);
        m_ui.fillRect(r.x + 1, r.y + 1, r.w - 2, r.h - 2, m_theme.field);
        const auto& font = uiFont(13);
        int selected = tab().page ? tab().page->selectedIndex(*m_select.element) : -1;
        for (size_t i = 0; i < m_select.options.size(); ++i) {
            float y = r.y + 1 + kOptionHeight * static_cast<float>(i);
            bool hovered = static_cast<int>(i) == m_select.hover;
            if (hovered)
                m_ui.fillRect(r.x + 1, y, r.w - 2, kOptionHeight, m_theme.focus);
            Color color = hovered ? Color { 255, 255, 255, 255 } : m_theme.text;
            if (static_cast<int>(i) == selected && !hovered)
                m_ui.fillRect(r.x + 1, y, 3, kOptionHeight, m_theme.focus);
            drawText(m_select.options[i], r.x + 10, y + 17, r.w - 16, color, font);
        }
    }

    void drawScrollbar()
    {
        const Tab& t = tab();
        float max = maxScroll(t);
        if (max <= 0)
            return;
        float viewHeight = viewport().height;
        float thumb = std::max(30.f, viewHeight * viewHeight / t.page->contentHeight());
        float y = pageTop() + (viewHeight - thumb) * (t.scrollY / max);
        m_ui.fillRect(static_cast<float>(m_ui.width()) - 9, y + 2, 6, thumb - 4, { 0, 0, 0, 90 });
    }

    void drawStatus()
    {
        const std::string& text = !tab().status.empty() ? tab().status : m_hoverLink;
        if (text.empty())
            return;
        const auto& font = uiFont(12);
        float width = std::min(font.measure(text) + 16, static_cast<float>(m_ui.width()) * 0.7f);
        float y = pageBottom() - 24;
        m_ui.fillRect(0, y, width + 1, 24, m_theme.border);
        m_ui.fillRect(0, y + 1, width, 23, m_theme.toolbar);
        drawText(text, 8, y + 16, width - 12, m_theme.text, font);
    }

    void drawTabStrip()
    {
        auto width = static_cast<float>(m_ui.width());
        m_ui.fillRect(0, 0, width, kTabStripHeight, m_theme.tabStrip);

        float available = width - 8 - 40;
        float tabWidth = std::min(kMaxTabWidth, available / static_cast<float>(m_tabs.size()));
        m_tabRects.clear();
        m_closeRects.clear();
        const auto& font = uiFont(13);
        for (size_t i = 0; i < m_tabs.size(); ++i) {
            const Tab& t = *m_tabs[i];
            Rect r { 8 + tabWidth * static_cast<float>(i), 5, tabWidth - 2, kTabStripHeight - 5 };
            bool active = i == m_active;
            m_ui.fillRect(r.x, r.y, r.w, r.h, active ? m_theme.toolbar : m_theme.tab);
            Rect close { r.x + r.w - 24, r.y + 5, 18, 18 };
            float textX = r.x + 10;
            if (t.loading()) {
                // A pulsing dot while the tab loads.
                float pulse = 0.5f + 0.5f * std::sin(static_cast<float>(SDL_GetTicks()) / 150.f);
                Color dot = m_theme.focus;
                dot.a = static_cast<uint8_t>(120 + 135 * pulse);
                m_ui.fillCircle(r.x + 14, r.y + 14, 4, dot);
                textX = r.x + 24;
            }
            bool showClose = r.w > 60;
            float textEnd = showClose ? close.x - 4 : r.x + r.w - 6;
            m_ui.setClip(static_cast<int>(r.x), 0, static_cast<int>(r.w), kTabStripHeight);
            drawText(tabTitle(t), textX, r.y + 19, textEnd - textX, active ? m_theme.text : m_theme.mutedText, font);
            m_ui.resetClip();
            if (showClose) {
                float cx = close.x + 9, cy = close.y + 9;
                m_ui.drawLine(cx - 4, cy - 4, cx + 4, cy + 4, 1.5f, m_theme.mutedText);
                m_ui.drawLine(cx - 4, cy + 4, cx + 4, cy - 4, 1.5f, m_theme.mutedText);
            }
            m_tabRects.push_back(r);
            m_closeRects.push_back(showClose ? close : Rect {});
        }
        float plusX = 8 + tabWidth * static_cast<float>(m_tabs.size()) + 6;
        m_newTabButton = { plusX, 6, 24, 24 };
        float cx = plusX + 12, cy = 18;
        m_ui.drawLine(cx - 6, cy, cx + 6, cy, 2, m_theme.icon);
        m_ui.drawLine(cx, cy - 6, cx, cy + 6, 2, m_theme.icon);
    }

    void drawToolbar()
    {
        auto width = static_cast<float>(m_ui.width());
        auto top = static_cast<float>(kTabStripHeight);
        const Tab& t = tab();
        m_ui.fillRect(0, top, width, kToolbarHeight - 1, m_theme.toolbar);
        m_ui.fillRect(0, top + kToolbarHeight - 1, width, 1, m_theme.border);

        m_backButton = { 8, top + 8, 28, 28 };
        m_forwardButton = { 40, top + 8, 28, 28 };
        m_reloadButton = { 72, top + 8, 28, 28 };

        bool canBack = t.historyIndex > 0;
        bool canForward = t.historyIndex + 1 < static_cast<int>(t.history.size());
        auto chevron = [&](const Rect& b, float direction, bool enabled) {
            float cx = b.x + b.w / 2, cy = b.y + b.h / 2;
            Color c = enabled ? m_theme.icon : m_theme.iconDisabled;
            m_ui.drawLine(cx + 3 * direction, cy - 7, cx - 4 * direction, cy, 2, c);
            m_ui.drawLine(cx - 4 * direction, cy, cx + 3 * direction, cy + 7, 2, c);
        };
        chevron(m_backButton, 1, canBack);
        chevron(m_forwardButton, -1, canForward);

        float cx = m_reloadButton.x + 14, cy = m_reloadButton.y + 14;
        if (t.loading()) {
            m_ui.drawLine(cx - 6, cy - 6, cx + 6, cy + 6, 2, m_theme.icon);
            m_ui.drawLine(cx - 6, cy + 6, cx + 6, cy - 6, 2, m_theme.icon);
        } else {
            m_ui.strokeCircle(cx, cy, 7, 2, m_theme.icon);
            m_ui.fillRect(cx + 1, cy - 10, 9, 8, m_theme.toolbar);
            m_ui.drawLine(cx + 1, cy - 7, cx + 6, cy - 10, 2, m_theme.icon);
            m_ui.drawLine(cx + 1, cy - 7, cx + 5, cy - 2, 2, m_theme.icon);
        }

        m_addressField = { 108, top + 7, width - 116, kFieldHeight };
        bool editing = m_focus == Focus::Address;
        TextField shown;
        shown.text = displayUrl();
        drawField(m_addressField, editing ? m_address : shown, editing, "Search or enter address");
        float right = m_addressField.x + m_addressField.w - 4;
        m_starButton = {};
        if (bookmarkable(t) && !editing) {
            m_starButton = { right - 26, m_addressField.y + 3, 26, m_addressField.h - 6 };
            m_ui.fillRect(m_starButton.x, m_starButton.y, m_starButton.w, m_starButton.h, m_theme.field);
            drawStar(m_starButton.x + 13, m_starButton.y + m_starButton.h / 2 + 1, 8, m_bookmarks.contains(t.page->url().serialize()));
            right -= 28;
        }
        if (std::abs(t.zoom - 1) > 0.001f) {
            const auto& font = uiFont(12);
            std::string label = std::to_string(static_cast<int>(std::lround(t.zoom * 100))) + "%";
            float w = font.measure(label) + 12;
            float lx = right - w, ly = m_addressField.y + 5;
            m_ui.fillRect(lx, ly, w, m_addressField.h - 10, m_theme.tab);
            font.draw(m_ui, label, lx + 6, ly + 14, m_theme.mutedText);
        }

        if (t.loading()) {
            constexpr float kBar = 180;
            float travel = width + kBar;
            float x = std::fmod(static_cast<float>(SDL_GetTicks()) * 0.6f, travel) - kBar;
            m_ui.fillRect(x, top + kToolbarHeight - 3, kBar, 3, m_theme.focus);
        }
    }

    void drawField(const Rect& f, const TextField& field, bool focused, std::string_view placeholder)
    {
        Color border = focused ? m_theme.focus : m_theme.fieldBorder;
        m_ui.fillRect(f.x, f.y, f.w, f.h, border);
        float inset = focused ? 2.f : 1.f;
        m_ui.fillRect(f.x + inset, f.y + inset, f.w - inset * 2, f.h - inset * 2, m_theme.field);

        const auto& font = uiFont(14);
        bool showPlaceholder = field.text.empty() && !focused;
        std::string_view text = showPlaceholder ? placeholder : std::string_view(field.text);
        float textX = f.x + 10;
        float available = f.w - 20;
        float caretX = focused ? font.measure(std::string_view(field.text).substr(0, field.caret)) : 0;
        float shift = std::max(0.f, caretX - available + 2); // keep the caret visible
        float baseline = f.y + f.h / 2 + 5;

        m_ui.setClip(static_cast<int>(f.x) + 2, static_cast<int>(f.y) + 2, static_cast<int>(f.w) - 4, static_cast<int>(f.h) - 4);
        if (focused && field.selectAll && !field.text.empty())
            m_ui.fillRect(textX - shift, f.y + 5, font.measure(field.text), f.h - 10, m_theme.selection);
        font.draw(m_ui, text, textX - shift, baseline, showPlaceholder ? m_theme.mutedText : m_theme.text);
        if (focused && !field.selectAll)
            m_ui.fillRect(textX - shift + caretX, f.y + 6, 1.5f, f.h - 12, m_theme.text);
        m_ui.resetClip();
    }

    void drawFindBar()
    {
        auto width = static_cast<float>(m_ui.width());
        float top = pageBottom();
        m_ui.fillRect(0, top, width, 1, m_theme.border);
        m_ui.fillRect(0, top + 1, width, kFindBarHeight - 1, m_theme.toolbar);

        const auto& font = uiFont(13);
        font.draw(m_ui, "Find", 12, top + 24, m_theme.text);
        m_findField = { 50, top + 5, std::min(320.f, width - 260), kFieldHeight - 2 };
        drawField(m_findField, m_find, m_focus == Focus::Find, "Find in page");

        float x = m_findField.x + m_findField.w + 12;
        std::string count;
        if (!m_find.text.empty())
            count = m_matches.empty() ? "No matches" : std::to_string(m_matchIndex + 1) + " of " + std::to_string(m_matches.size());
        Color countColor = m_matches.empty() && !m_find.text.empty() ? Color { 200, 60, 50, 255 } : m_theme.mutedText;
        font.draw(m_ui, count, x, top + 24, countColor);
        x += std::max(90.f, font.measure(count) + 12);

        m_findPrevButton = { x, top + 7, 24, 24 };
        m_findNextButton = { x + 28, top + 7, 24, 24 };
        auto arrow = [&](const Rect& b, float direction) {
            float cx = b.x + 12, cy = b.y + 12;
            m_ui.drawLine(cx - 6, cy + 3 * direction, cx, cy - 3 * direction, 2, m_theme.icon);
            m_ui.drawLine(cx, cy - 3 * direction, cx + 6, cy + 3 * direction, 2, m_theme.icon);
        };
        arrow(m_findPrevButton, 1);
        arrow(m_findNextButton, -1);

        m_findCloseButton = { width - 34, top + 7, 24, 24 };
        float cx = m_findCloseButton.x + 12, cy = m_findCloseButton.y + 12;
        m_ui.drawLine(cx - 5, cy - 5, cx + 5, cy + 5, 1.5f, m_theme.icon);
        m_ui.drawLine(cx - 5, cy + 5, cx + 5, cy - 5, 1.5f, m_theme.icon);
    }

    // --- Snapshots for testing ---------------------------------------------
    // VIREO_SNAPSHOT=out.png saves the window as a PNG and quits once every
    // tab has loaded; VIREO_SNAPSHOT_FIND=words opens the find bar first, and
    // VIREO_SNAPSHOT_TYPE=text types into the first text field;
    // VIREO_SNAPSHOT_DRAG=x1,y1,x2,y2 drags out a text selection, and
    // VIREO_SNAPSHOT_COPY=file saves the selected text; VIREO_SNAPSHOT_ZOOM=n
    // zooms n steps in (or out, if negative); VIREO_SNAPSHOT_ADDRESS=text types
    // into the address bar; VIREO_SNAPSHOT_LIBRARY=1 uses the history and
    // bookmark files (point XDG_DATA_HOME somewhere safe).

    bool snapshotReady()
    {
        const char* path = std::getenv("VIREO_SNAPSHOT");
        if (!path)
            return false;
        if (std::any_of(m_tabs.begin(), m_tabs.end(), [](const auto& t) { return t->loading() || !t->page; }))
            return false;

        if (const char* text = std::getenv("VIREO_SNAPSHOT_TYPE"); text && !m_snapshotTypeDone && tab().page) {
            m_snapshotTypeDone = true;
            while (tab().page->focusNextControl(true) && !tab().page->focusedControlTakesText()) {
            }
            setFocus(Focus::Control);
            tab().page->typeText(text);
        }
        if (const char* find = std::getenv("VIREO_SNAPSHOT_FIND"); find && !m_snapshotFindDone) {
            m_snapshotFindDone = true;
            openFind();
            m_find.set(find);
            m_find.selectAll = false;
            updateMatches(true);
        }
        if (const char* zoom = std::getenv("VIREO_SNAPSHOT_ZOOM"); zoom && !m_snapshotZoomDone) {
            m_snapshotZoomDone = true; // zoom steps: "2" = two steps in, "-1" = one out
            for (int steps = std::atoi(zoom), i = 0; i < std::abs(steps); ++i)
                zoomBy(steps > 0 ? 1 : -1);
        }
        if (const char* typed = std::getenv("VIREO_SNAPSHOT_ADDRESS"); typed && !m_snapshotAddressDone) {
            m_snapshotAddressDone = true; // type into the address bar (suggestions)
            focusAddress();
            m_address.selectAll = false;
            m_address.text.clear();
            m_address.caret = 0;
            m_address.insert(typed);
            updateSuggestions();
        }
        if (const char* drag = std::getenv("VIREO_SNAPSHOT_DRAG"); drag && !m_snapshotDragDone) {
            // "x1,y1,x2,y2" in window pixels: press, move and release the mouse
            m_snapshotDragDone = true;
            float x1 = 0, y1 = 0, x2 = 0, y2 = 0;
            if (std::sscanf(drag, "%f,%f,%f,%f", &x1, &y1, &x2, &y2) == 4) {
                mousePressed(SDL_BUTTON_LEFT, x1, y1);
                mouseMoved(x2, y2);
                m_selecting = false;
                if (const char* out = std::getenv("VIREO_SNAPSHOT_COPY"))
                    writeFile(out, tab().page ? tab().page->selectedText() : "");
            }
        }
        // VIREO_SNAPSHOT_WAIT=ms: after the actions above, let timers and
        // requests run for a while.
        if (const char* wait = std::getenv("VIREO_SNAPSHOT_WAIT")) {
            auto now = std::chrono::steady_clock::now();
            if (m_snapshotReadySince == std::chrono::steady_clock::time_point {})
                m_snapshotReadySince = now;
            if (now - m_snapshotReadySince < std::chrono::milliseconds(std::atoi(wait)))
                return false;
        }
        render();
        m_canvas.writePng(path);
        return true;
    }

    struct RetiredLoad {
        std::shared_ptr<LoadJob> job;
        std::jthread thread;
    };

    Config m_config;
    Theme m_theme;

    SDL_Window* m_window = nullptr;
    SDL_Renderer* m_renderer = nullptr;
    SDL_Texture* m_texture = nullptr;
    SDL_Cursor* m_arrowCursor = nullptr;
    SDL_Cursor* m_handCursor = nullptr;
    SDL_Cursor* m_textCursor = nullptr;

    std::unique_ptr<talon::layout::FontProvider> m_fonts; // the window's own text and built-in pages
    talon::gfx::Canvas m_canvas; // device pixels
    float m_scale = 1;           // device pixels per UI unit
    float m_mouseFactor = 1;     // UI units per SDL window coordinate
    UiCanvas m_ui { m_canvas, m_scale };
    bool m_dirty = true;
    Uint32 m_loadEvent = 0;
    Uint32 m_fetchEvent = 0;

    std::vector<std::unique_ptr<Tab>> m_tabs;
    size_t m_active = 0;
    std::vector<std::string> m_closedTabs;
    std::vector<RetiredLoad> m_retired;

    Focus m_focus = Focus::Page;
    TextField m_address;
    TextField m_find;
    bool m_findOpen = false;
    bool m_findDirty = false;
    std::vector<talon::Page::TextMatch> m_matches;
    struct DownloadEntry {
        std::shared_ptr<Download> download;
        std::shared_ptr<LoadJob> job; // until its thread is done
        std::jthread thread;
    };
    std::vector<DownloadEntry> m_downloads;
    int m_downloadCounter = 0;
    bool m_shelfOpen = false;
    std::vector<std::pair<Rect, size_t>> m_shelfItems; // drawn items -> index in m_downloads
    Rect m_shelfClose;
    History m_history;
    Bookmarks m_bookmarks;
    bool m_keepLibrary = false;        // read and write the history/bookmark files
    std::vector<Suggestion> m_suggestions; // under the address bar while typing
    int m_suggestionIndex = -1;
    Rect m_suggestionBox;
    Rect m_starButton;
    static constexpr float kSuggestionHeight = 40;
    bool m_selecting = false; // dragging out a text selection
    std::chrono::steady_clock::time_point m_lastBackgroundTimers {};
    talon::Page::TextPosition m_selectionAnchor;
    int m_matchIndex = -1;
    bool m_snapshotFindDone = false;
    bool m_snapshotDragDone = false;
    std::chrono::steady_clock::time_point m_snapshotReadySince {};
    bool m_snapshotZoomDone = false;
    bool m_snapshotAddressDone = false;
    bool m_snapshotTypeDone = false;

    std::string m_hoverLink;
    talon::net::CookieJar m_cookies; // shared by all tabs' loads
    std::unique_ptr<talon::net::HttpCache> m_cache; // shared too; null if turned off
    bool m_reloading = false;
    SelectPopup m_select;
    bool m_selectOpen = false;

    std::vector<Rect> m_tabRects, m_closeRects;
    Rect m_newTabButton, m_backButton, m_forwardButton, m_reloadButton, m_addressField;
    Rect m_findField, m_findPrevButton, m_findNextButton, m_findCloseButton;
};

} // namespace

int runBrowser(const std::vector<std::string>& inputs)
{
    Config config = loadConfig();
    for (const auto& warning : config.warnings)
        std::cerr << "vireo: " << warning << "\n";
    BrowserWindow window(std::move(config));
    if (!window.init())
        return 1;
    window.openInitial(inputs);
    return window.run();
}

} // namespace vireo
