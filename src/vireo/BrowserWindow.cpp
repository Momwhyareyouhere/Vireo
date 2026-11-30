#include "BrowserWindow.h"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <atomic>
#include <memory>
#include <mutex>
#include <thread>
#include <optional>
#include <vector>

#include <SDL3/SDL.h>

#include "UrlInput.h"
#include "talon/Page.h"
#include "talon/gfx/Canvas.h"

namespace vireo {

namespace {

using talon::gfx::Color;

constexpr int kToolbarHeight = 44;
constexpr float kScrollStep = 60;

constexpr Color kToolbarColor { 246, 246, 247, 255 };
constexpr Color kToolbarBorder { 214, 214, 218, 255 };
constexpr Color kIconColor { 60, 60, 67, 255 };
constexpr Color kIconDisabled { 190, 190, 196, 255 };
constexpr Color kFieldColor { 255, 255, 255, 255 };
constexpr Color kFieldBorder { 200, 200, 206, 255 };
constexpr Color kFocusColor { 52, 120, 246, 255 };
constexpr Color kSelectionColor { 180, 213, 254, 255 };
constexpr Color kTextColor { 28, 28, 30, 255 };
constexpr Color kMutedText { 120, 120, 128, 255 };

const char* kStartPage = R"HTML(<!doctype html>
<title>Vireo</title>
<style>
  body { font-family: sans-serif; color: #1c1c1e; max-width: 640px; margin: 80px auto; padding: 0 24px }
  h1 { font-size: 44px; margin: 0 0 4px; color: #2f6f4f }
  p.tag { color: #6b6b70; margin-top: 0; font-size: 18px }
  h2 { font-size: 16px; margin-top: 36px; color: #3a3a3c }
  li { margin: 6px 0 }
  code { background: #f0f0f2; padding: 1px 5px }
</style>
<h1>Vireo</h1>
<p class=tag>A lightweight, fast, hackable browser &middot; Talon engine</p>
<h2>Try</h2>
<ul>
  <li><a href="https://example.com/">example.com</a></li>
  <li><a href="https://en.wikipedia.org/wiki/Kestrel">Wikipedia: Kestrel</a></li>
  <li><a href="https://info.cern.ch/hypertext/WWW/TheProject.html">The first website (1991)</a></li>
  <li><a href="https://lite.cnn.com/">CNN Lite</a></li>
</ul>
<h2>Keys</h2>
<ul>
  <li><code>Ctrl+L</code> address bar &middot; <code>Enter</code> go &middot; <code>Esc</code> cancel</li>
  <li><code>Alt+Left</code> / <code>Alt+Right</code> back / forward &middot; <code>F5</code> reload</li>
  <li><code>Space</code>, arrows, <code>PgUp</code>/<code>PgDn</code>, <code>Home</code>/<code>End</code> scroll</li>
  <li><code>Ctrl+Q</code> quit</li>
</ul>
<p>Type words instead of a URL to search the web.</p>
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

size_t previousCharacter(const std::string& s, size_t pos)
{
    if (pos == 0)
        return 0;
    --pos;
    while (pos > 0 && (static_cast<unsigned char>(s[pos]) & 0xC0) == 0x80)
        --pos;
    return pos;
}

size_t nextCharacter(const std::string& s, size_t pos)
{
    if (pos >= s.size())
        return s.size();
    ++pos;
    while (pos < s.size() && (static_cast<unsigned char>(s[pos]) & 0xC0) == 0x80)
        ++pos;
    return pos;
}

// A page load running on a background thread. The worker fills in results
// under `mutex` and wakes the window with an SDL event; the window takes
// ownership of the page, so the two threads never touch the same page.
struct LoadJob {
    talon::net::URL url;
    int historyTarget = -1; // -1: push a new history entry
    std::mutex mutex;
    bool pageReady = false, committed = false;
    std::unique_ptr<talon::layout::FontProvider> fonts; // owned by the page's thread until handed over
    std::unique_ptr<talon::Page> page;
    std::string error;
    size_t pendingImages = 0;
    bool imagesReady = false, imagesTaken = false;
    talon::Page::ImageMap images;
    std::atomic<bool> finished { false };
};

void runLoadJob(LoadJob& job, talon::layout::Viewport viewport, Uint32 eventType, std::stop_token stop)
{
    auto notify = [eventType] {
        SDL_Event event {};
        event.type = eventType;
        SDL_PushEvent(&event);
    };
    talon::net::LoadOptions options;
    options.stop = stop;

    // FreeType isn't thread-safe, so every load gets its own fonts; the
    // page keeps using them on the window's thread afterwards.
    auto fonts = talon::layout::createSystemFontProvider();
    auto page = talon::Page::load(job.url, *fonts, viewport, options, talon::Page::Subresources::Stylesheets);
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

struct Button {
    float x, y, size;
    bool contains(float px, float py) const { return px >= x && px < x + size && py >= y && py < y + size; }
};

class BrowserWindow {
public:
    ~BrowserWindow()
    {
        // Stop and join every load before SDL goes away.
        if (m_job)
            m_jobThread.request_stop();
        for (auto& retired : m_retired)
            retired.thread.request_stop();
        m_jobThread = {};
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
        m_window = SDL_CreateWindow("Vireo", 1280, 860, SDL_WINDOW_RESIZABLE);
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
        m_loadEvent = SDL_RegisterEvents(1);

        int w = 0, h = 0;
        SDL_GetWindowSizeInPixels(m_window, &w, &h);
        resize(w, h);
        return true;
    }

    void openInitial(const std::string& input)
    {
        if (input.empty())
            showStartPage();
        else
            navigate(input);
    }

    int run()
    {
        render();
        bool running = true;
        while (running) {
            // Sleep until something happens; while loading, wake ~30 times a
            // second to animate the progress bar.
            SDL_Event event;
            bool got = m_job ? SDL_WaitEventTimeout(&event, 33) : SDL_WaitEvent(&event);
            if (!got && !m_job)
                break;
            if (got) {
                do {
                    running = handle(event) && running;
                } while (running && SDL_PollEvent(&event));
            }
            if (m_job)
                m_dirty = true;
            if (running && m_dirty)
                render();
        }
        return 0;
    }

private:
    // --- Navigation ---------------------------------------------------------

    talon::layout::Viewport viewport() const
    {
        return { static_cast<float>(m_canvas.width()), static_cast<float>(std::max(1, m_canvas.height() - kToolbarHeight)) };
    }

    std::unique_ptr<talon::Page> startPage(const talon::net::URL& url)
    {
        return talon::Page::fromResponse(htmlResponse(kStartPage, url), *m_fonts, viewport(), talon::Page::Subresources::None);
    }

    std::unique_ptr<talon::Page> errorPage(const talon::net::URL& url, const std::string& error)
    {
        std::string html = "<title>Can't open page</title>"
                           "<body style='font-family:sans-serif;max-width:640px;margin:80px auto'>"
                           "<h1 style='color:#b3261e'>Can't open this page</h1><p>"
            + escapeHtml(error) + "</p><p style='color:#666'>" + escapeHtml(url.serialize()) + "</p>";
        return talon::Page::fromResponse(htmlResponse(html, url), *m_fonts, viewport(), talon::Page::Subresources::None);
    }

    void showStartPage()
    {
        commitPage(startPage(*talon::net::URL::parse("about:home")), nullptr, -1);
    }

    void navigate(const std::string& input)
    {
        auto url = urlFromUserInput(input);
        if (!url) {
            m_status = "Not a valid address: " + input;
            m_dirty = true;
            return;
        }
        load(*url, -1);
    }

    // Starts loading `url` in the background. The current page stays
    // interactive until the new one is ready.
    void load(const talon::net::URL& url, int historyTarget)
    {
        stopEditing();
        cancelLoad();
        if (url.serialize() == "about:home") {
            commitPage(startPage(url), nullptr, historyTarget);
            return;
        }

        auto job = std::make_shared<LoadJob>();
        job->url = url;
        job->historyTarget = historyTarget;
        talon::layout::Viewport size = viewport();
        Uint32 eventType = m_loadEvent;
        m_jobThread = std::jthread([job, size, eventType](std::stop_token stop) { runLoadJob(*job, size, eventType, stop); });
        m_job = std::move(job);
        m_status = "Loading " + url.serialize() + " ...";
        SDL_SetWindowTitle(m_window, "Loading... - Vireo");
        m_dirty = true;
    }

    void cancelLoad()
    {
        if (!m_job)
            return;
        m_jobThread.request_stop();
        // Don't wait for the thread here: it notices the stop within ~100 ms
        // and is joined later, once it has finished.
        m_retired.push_back({ std::move(m_job), std::move(m_jobThread) });
        m_job.reset();
        m_status.clear();
        updateTitle();
        m_dirty = true;
    }

    void reapRetired()
    {
        std::erase_if(m_retired, [](const RetiredLoad& r) { return r.job->finished.load(); });
    }

    // Called on the window's thread when a load job reports progress.
    void onLoadEvent()
    {
        reapRetired();
        if (!m_job)
            return;

        bool commitNow = false, haveImages = false;
        std::unique_ptr<talon::Page> page;
        std::unique_ptr<talon::layout::FontProvider> fonts;
        std::string error;
        talon::Page::ImageMap images;
        {
            std::lock_guard lock(m_job->mutex);
            if (m_job->pageReady && !m_job->committed) {
                commitNow = true;
                m_job->committed = true;
                page = std::move(m_job->page);
                fonts = std::move(m_job->fonts);
                error = m_job->error;
            }
            if (m_job->imagesReady && !m_job->imagesTaken) {
                haveImages = true;
                m_job->imagesTaken = true;
                images = std::move(m_job->images);
            }
        }

        if (commitNow) {
            if (page)
                commitPage(std::move(page), std::move(fonts), m_job->historyTarget);
            else
                commitPage(errorPage(m_job->url, error), nullptr, m_job->historyTarget);
            m_status = m_job->pendingImages ? "Loading " + std::to_string(m_job->pendingImages) + " images ..." : "";
        }
        if (haveImages && m_page && !images.empty()) {
            m_page->addImages(std::move(images));
            scrollTo(m_scrollY); // the page may have changed height
        }
        if (m_job->finished) {
            m_jobThread = {}; // joins: the thread has already finished its work
            m_job.reset();
            m_status.clear();
        }
        m_dirty = true;
    }

    void commitPage(std::unique_ptr<talon::Page> page, std::unique_ptr<talon::layout::FontProvider> fonts, int historyTarget)
    {
        // Order matters: the old page uses the old fonts, so it goes first.
        m_page = std::move(page);
        m_pageFonts = std::move(fonts);
        m_page->setViewport(viewport());
        if (historyTarget < 0) {
            pushHistory(m_page->url());
        } else {
            m_historyIndex = historyTarget;
            m_history[static_cast<size_t>(historyTarget)] = m_page->url();
        }
        pageChanged();
    }

    void pushHistory(const talon::net::URL& url)
    {
        m_history.resize(static_cast<size_t>(m_historyIndex + 1));
        m_history.push_back(url);
        m_historyIndex = static_cast<int>(m_history.size()) - 1;
    }

    void goBack()
    {
        if (m_historyIndex > 0)
            load(m_history[static_cast<size_t>(m_historyIndex - 1)], m_historyIndex - 1);
    }

    void goForward()
    {
        if (m_historyIndex + 1 < static_cast<int>(m_history.size()))
            load(m_history[static_cast<size_t>(m_historyIndex + 1)], m_historyIndex + 1);
    }

    void reload()
    {
        if (m_page)
            load(m_page->url(), m_historyIndex);
    }

    void updateTitle()
    {
        std::string title = m_page && !m_page->title().empty() ? m_page->title() + " - Vireo" : "Vireo";
        SDL_SetWindowTitle(m_window, title.c_str());
    }

    void pageChanged()
    {
        m_scrollY = 0;
        if (m_page && m_page->url().fragment())
            scrollToFragment(*m_page->url().fragment());
        updateTitle();
        m_dirty = true;
    }

    void scrollToFragment(const std::string& fragment)
    {
        if (auto y = m_page->anchorPosition(talon::net::percentDecode(fragment)))
            scrollTo(*y);
    }

    void followLink(const talon::net::URL& url)
    {
        // Same page, different #fragment: just scroll.
        if (m_page && url.serialize(false) == m_page->url().serialize(false) && url.fragment()) {
            pushHistory(url);
            scrollToFragment(*url.fragment());
            return;
        }
        load(url, -1);
    }

    // --- Scrolling ----------------------------------------------------------

    float maxScroll() const
    {
        if (!m_page)
            return 0;
        return std::max(0.f, m_page->contentHeight() - viewport().height);
    }

    void scrollTo(float y)
    {
        float clamped = std::clamp(y, 0.f, maxScroll());
        if (clamped != m_scrollY) {
            m_scrollY = clamped;
            m_dirty = true;
        }
    }

    void scrollBy(float dy) { scrollTo(m_scrollY + dy); }

    // --- Address bar --------------------------------------------------------

    void startEditing()
    {
        m_editing = true;
        m_addressText = displayUrl();
        m_caret = m_addressText.size();
        m_selectAll = true;
        SDL_StartTextInput(m_window);
        m_dirty = true;
    }

    void stopEditing()
    {
        if (!m_editing)
            return;
        m_editing = false;
        m_selectAll = false;
        SDL_StopTextInput(m_window);
        m_dirty = true;
    }

    std::string displayUrl() const
    {
        if (!m_page)
            return {};
        std::string url = m_page->url().serialize();
        return url == "about:home" ? std::string {} : url;
    }

    void insertText(std::string_view text)
    {
        if (m_selectAll) {
            m_addressText.clear();
            m_caret = 0;
            m_selectAll = false;
        }
        std::string clean;
        for (char c : text) {
            if (c != '\n' && c != '\r')
                clean += c;
        }
        m_addressText.insert(m_caret, clean);
        m_caret += clean.size();
        m_dirty = true;
    }

    // --- Events -------------------------------------------------------------

    bool handle(const SDL_Event& event)
    {
        if (event.type == m_loadEvent) {
            onLoadEvent();
            return true;
        }
        switch (event.type) {
        case SDL_EVENT_QUIT:
            return false;
        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
            resize(event.window.data1, event.window.data2);
            break;
        case SDL_EVENT_WINDOW_EXPOSED:
            m_dirty = true;
            break;
        case SDL_EVENT_MOUSE_WHEEL: {
            float y = event.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -event.wheel.y : event.wheel.y;
            scrollBy(-y * kScrollStep);
            break;
        }
        case SDL_EVENT_MOUSE_MOTION:
            mouseMoved(event.motion.x, event.motion.y);
            break;
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
            mousePressed(event.button.button, event.button.x, event.button.y);
            break;
        case SDL_EVENT_TEXT_INPUT:
            if (m_editing)
                insertText(event.text.text);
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

        // Shortcuts that work everywhere.
        if (ctrl && (key == SDLK_Q || key == SDLK_W))
            return false;
        if ((ctrl && key == SDLK_L) || key == SDLK_F6) {
            startEditing();
            return true;
        }
        if (key == SDLK_F5 || (ctrl && key == SDLK_R)) {
            reload();
            return true;
        }
        if (alt && key == SDLK_LEFT) {
            goBack();
            return true;
        }
        if (alt && key == SDLK_RIGHT) {
            goForward();
            return true;
        }

        if (m_editing)
            return editKey(key, ctrl);

        float page = viewport().height * 0.9f;
        switch (key) {
        case SDLK_DOWN: scrollBy(kScrollStep); break;
        case SDLK_UP: scrollBy(-kScrollStep); break;
        case SDLK_PAGEDOWN: scrollBy(page); break;
        case SDLK_PAGEUP: scrollBy(-page); break;
        case SDLK_SPACE: scrollBy(shift ? -page : page); break;
        case SDLK_HOME: scrollTo(0); break;
        case SDLK_END: scrollTo(maxScroll()); break;
        case SDLK_BACKSPACE: goBack(); break;
        case SDLK_ESCAPE: cancelLoad(); break;
        default: break;
        }
        return true;
    }

    bool editKey(SDL_Keycode key, bool ctrl)
    {
        switch (key) {
        case SDLK_RETURN:
        case SDLK_KP_ENTER: {
            std::string input = m_addressText;
            stopEditing();
            navigate(input);
            break;
        }
        case SDLK_ESCAPE:
            stopEditing();
            break;
        case SDLK_BACKSPACE:
            if (m_selectAll) {
                insertText("");
            } else if (m_caret > 0) {
                size_t start = previousCharacter(m_addressText, m_caret);
                m_addressText.erase(start, m_caret - start);
                m_caret = start;
            }
            break;
        case SDLK_DELETE:
            if (m_selectAll) {
                insertText("");
            } else if (m_caret < m_addressText.size()) {
                m_addressText.erase(m_caret, nextCharacter(m_addressText, m_caret) - m_caret);
            }
            break;
        case SDLK_LEFT:
            m_caret = m_selectAll ? 0 : previousCharacter(m_addressText, m_caret);
            m_selectAll = false;
            break;
        case SDLK_RIGHT:
            m_caret = m_selectAll ? m_addressText.size() : nextCharacter(m_addressText, m_caret);
            m_selectAll = false;
            break;
        case SDLK_HOME:
            m_caret = 0;
            m_selectAll = false;
            break;
        case SDLK_END:
            m_caret = m_addressText.size();
            m_selectAll = false;
            break;
        case SDLK_A:
            if (ctrl)
                m_selectAll = true;
            break;
        case SDLK_C:
            if (ctrl)
                SDL_SetClipboardText(m_addressText.c_str());
            break;
        case SDLK_V:
            if (ctrl) {
                if (char* text = SDL_GetClipboardText()) {
                    insertText(text);
                    SDL_free(text);
                }
            }
            break;
        default:
            break;
        }
        m_dirty = true;
        return true;
    }

    void mouseMoved(float x, float y)
    {
        std::string hover;
        SDL_Cursor* cursor = m_arrowCursor;
        if (y >= kToolbarHeight && m_page) {
            if (auto link = m_page->linkAt(x, y - kToolbarHeight + m_scrollY, m_scrollY)) {
                hover = link->serialize();
                cursor = m_handCursor;
            }
        } else if (x >= m_field.x && x < m_field.x + m_field.size && y >= m_field.y && y < m_field.y + kFieldHeight) {
            cursor = m_textCursor;
        }
        SDL_SetCursor(cursor);
        if (hover != m_hoverLink) {
            m_hoverLink = hover;
            m_dirty = true;
        }
    }

    void mousePressed(uint8_t button, float x, float y)
    {
        if (button == SDL_BUTTON_X1) {
            goBack();
            return;
        }
        if (button == SDL_BUTTON_X2) {
            goForward();
            return;
        }
        if (button != SDL_BUTTON_LEFT)
            return;

        if (y < kToolbarHeight) {
            if (m_backButton.contains(x, y))
                goBack();
            else if (m_forwardButton.contains(x, y))
                goForward();
            else if (m_reloadButton.contains(x, y))
                m_job ? cancelLoad() : reload();
            else if (x >= m_field.x && x < m_field.x + m_field.size)
                startEditing();
            return;
        }
        stopEditing();
        if (m_page) {
            if (auto link = m_page->linkAt(x, y - kToolbarHeight + m_scrollY, m_scrollY))
                followLink(*link);
        }
    }

    // --- Drawing ------------------------------------------------------------

    void resize(int width, int height)
    {
        width = std::max(width, 200);
        height = std::max(height, kToolbarHeight + 50);
        if (m_texture)
            SDL_DestroyTexture(m_texture);
        m_texture = SDL_CreateTexture(m_renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, width, height);
        m_canvas.resize(width, height);
        if (m_page)
            m_page->setViewport(viewport());
        scrollTo(m_scrollY);
        m_dirty = true;
    }

    void render()
    {
        m_dirty = false;
        int width = m_canvas.width();
        int height = m_canvas.height();

        // Page
        m_canvas.setClip(0, kToolbarHeight, width, height - kToolbarHeight);
        if (m_page) {
            m_canvas.fillRect(0, kToolbarHeight, static_cast<float>(width), static_cast<float>(height - kToolbarHeight), m_page->displayList().background);
            talon::paint::rasterize(m_page->displayList(), m_canvas, 0, static_cast<float>(kToolbarHeight) - m_scrollY,
                                    static_cast<float>(kToolbarHeight));
        }
        drawScrollbar();
        drawStatus();
        m_canvas.resetClip();
        drawToolbar();

        SDL_UpdateTexture(m_texture, nullptr, m_canvas.pixels(), width * 4);
        SDL_RenderClear(m_renderer);
        SDL_RenderTexture(m_renderer, m_texture, nullptr, nullptr);
        SDL_RenderPresent(m_renderer);
    }

    void drawScrollbar()
    {
        float max = maxScroll();
        if (max <= 0)
            return;
        float viewHeight = viewport().height;
        float thumb = std::max(30.f, viewHeight * viewHeight / m_page->contentHeight());
        float y = kToolbarHeight + (viewHeight - thumb) * (m_scrollY / max);
        m_canvas.fillRect(static_cast<float>(m_canvas.width()) - 9, y + 2, 6, thumb - 4, { 0, 0, 0, 90 });
    }

    void drawStatus()
    {
        const std::string& text = !m_status.empty() ? m_status : m_hoverLink;
        if (text.empty())
            return;
        const auto& font = m_fonts->font({ "sans-serif", 12, 400, false });
        float width = std::min(font.measure(text) + 16, static_cast<float>(m_canvas.width()) * 0.7f);
        float y = static_cast<float>(m_canvas.height()) - 24;
        m_canvas.fillRect(0, y, width + 1, 24, kToolbarBorder);
        m_canvas.fillRect(0, y + 1, width, 23, kToolbarColor);
        m_canvas.setClip(0, static_cast<int>(y), static_cast<int>(width) - 4, 24);
        font.draw(m_canvas, text, 8, y + 16, kTextColor);
        m_canvas.setClip(0, kToolbarHeight, m_canvas.width(), m_canvas.height() - kToolbarHeight);
    }

    void drawToolbar()
    {
        auto width = static_cast<float>(m_canvas.width());
        m_canvas.fillRect(0, 0, width, kToolbarHeight - 1, kToolbarColor);
        m_canvas.fillRect(0, kToolbarHeight - 1, width, 1, kToolbarBorder);

        m_backButton = { 8, 8, 28 };
        m_forwardButton = { 40, 8, 28 };
        m_reloadButton = { 72, 8, 28 };

        // Back / forward chevrons
        bool canBack = m_historyIndex > 0;
        bool canForward = m_historyIndex + 1 < static_cast<int>(m_history.size());
        auto chevron = [&](const Button& b, float direction, bool enabled) {
            float cx = b.x + b.size / 2, cy = b.y + b.size / 2;
            Color c = enabled ? kIconColor : kIconDisabled;
            m_canvas.drawLine(cx + 3 * direction, cy - 7, cx - 4 * direction, cy, 2, c);
            m_canvas.drawLine(cx - 4 * direction, cy, cx + 3 * direction, cy + 7, 2, c);
        };
        chevron(m_backButton, 1, canBack);
        chevron(m_forwardButton, -1, canForward);

        float cx = m_reloadButton.x + 14, cy = m_reloadButton.y + 14;
        if (m_job) {
            // Stop: an X
            m_canvas.drawLine(cx - 6, cy - 6, cx + 6, cy + 6, 2, kIconColor);
            m_canvas.drawLine(cx - 6, cy + 6, cx + 6, cy - 6, 2, kIconColor);
        } else {
            // Reload: a circle with a gap and an arrowhead
            m_canvas.strokeCircle(cx, cy, 7, 2, kIconColor);
            m_canvas.fillRect(cx + 1, cy - 10, 9, 8, kToolbarColor);
            m_canvas.drawLine(cx + 1, cy - 7, cx + 6, cy - 10, 2, kIconColor);
            m_canvas.drawLine(cx + 1, cy - 7, cx + 5, cy - 2, 2, kIconColor);
        }

        // Loading: a bar sliding along the bottom of the toolbar
        if (m_job) {
            constexpr float kBar = 180;
            float travel = width + kBar;
            float x = std::fmod(static_cast<float>(SDL_GetTicks()) * 0.6f, travel) - kBar;
            m_canvas.fillRect(x, kToolbarHeight - 3, kBar, 3, kFocusColor);
        }

        // Address field
        m_field = { 108, 7, width - 116 };
        float fx = m_field.x, fy = m_field.y, fw = m_field.size;
        Color border = m_editing ? kFocusColor : kFieldBorder;
        m_canvas.fillRect(fx, fy, fw, kFieldHeight, border);
        float inset = m_editing ? 2.f : 1.f;
        m_canvas.fillRect(fx + inset, fy + inset, fw - inset * 2, kFieldHeight - inset * 2, kFieldColor);

        const auto& font = m_fonts->font({ "sans-serif", 14, 400, false });
        std::string text = m_editing ? m_addressText : displayUrl();
        bool placeholder = text.empty() && !m_editing;
        if (placeholder)
            text = "Search or enter address";

        float textX = fx + 10;
        float available = fw - 20;
        float caretX = m_editing ? font.measure(std::string_view(text).substr(0, m_caret)) : 0;
        float shift = std::max(0.f, caretX - available + 2); // keep the caret visible
        float baseline = fy + 20;

        m_canvas.setClip(static_cast<int>(fx) + 2, static_cast<int>(fy) + 2, static_cast<int>(fw) - 4, kFieldHeight - 4);
        if (m_editing && m_selectAll && !text.empty())
            m_canvas.fillRect(textX - shift, fy + 5, font.measure(text), kFieldHeight - 10, kSelectionColor);
        font.draw(m_canvas, text, textX - shift, baseline, placeholder ? kMutedText : kTextColor);
        if (m_editing && !m_selectAll)
            m_canvas.fillRect(textX - shift + caretX, fy + 6, 1.5f, kFieldHeight - 12, kTextColor);
        m_canvas.resetClip();
    }

    static constexpr int kFieldHeight = 30;

    SDL_Window* m_window = nullptr;
    SDL_Renderer* m_renderer = nullptr;
    SDL_Texture* m_texture = nullptr;
    SDL_Cursor* m_arrowCursor = nullptr;
    SDL_Cursor* m_handCursor = nullptr;
    SDL_Cursor* m_textCursor = nullptr;

    struct RetiredLoad {
        std::shared_ptr<LoadJob> job;
        std::jthread thread;
    };

    std::unique_ptr<talon::layout::FontProvider> m_fonts;     // the window's own text (toolbar, built-in pages)
    std::unique_ptr<talon::layout::FontProvider> m_pageFonts; // the current page's fonts (declared before the page)
    std::unique_ptr<talon::Page> m_page;

    Uint32 m_loadEvent = 0;
    std::shared_ptr<LoadJob> m_job;
    std::jthread m_jobThread;
    std::vector<RetiredLoad> m_retired;
    talon::gfx::Canvas m_canvas;
    bool m_dirty = true;
    float m_scrollY = 0;

    std::vector<talon::net::URL> m_history;
    int m_historyIndex = -1;

    bool m_editing = false;
    bool m_selectAll = false;
    std::string m_addressText;
    size_t m_caret = 0;

    std::string m_hoverLink;
    std::string m_status;

    Button m_backButton {}, m_forwardButton {}, m_reloadButton {};
    Button m_field {}; // x, y and width (in `size`)
};

} // namespace

int runBrowser(const std::string& initialInput)
{
    BrowserWindow window;
    if (!window.init())
        return 1;
    window.openInitial(initialInput);
    return window.run();
}

} // namespace vireo
