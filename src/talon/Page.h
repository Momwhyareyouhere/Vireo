#pragma once

#include <atomic>
#include <expected>
#include <filesystem>
#include <functional>
#include <mutex>
#include <thread>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "talon/css/StyleResolver.h"
#include "talon/dom/Node.h"
#include "talon/layout/Layout.h"
#include "talon/net/Loader.h"
#include "talon/paint/DisplayList.h"

namespace talon::script {
class DomBindings;
class Engine;
struct FetchRequest;
}

namespace talon {

class PageScriptHost;

class PageImages;
class PageForms;

// A loaded web page and everything derived from it: DOM, styles, layout and
// display list. This is the engine's main entry point for a browser.
class Page {
public:
    // What to fetch besides the page itself.
    enum class Subresources { None, Stylesheets, All };

    using ImageMap = std::unordered_map<std::string, std::shared_ptr<const gfx::Image>>;

    struct Timings {
        double load = 0, parse = 0, stylesheets = 0, scripts = 0, style = 0, fonts = 0, images = 0, layout = 0, paint = 0;
        size_t imageCount = 0;
        size_t fontCount = 0;
    };

    // Fetches `url` (following redirects) and builds the page.
    static std::expected<std::unique_ptr<Page>, std::string>
    load(const net::URL& url, layout::FontProvider& fonts, const layout::Viewport& viewport,
         const net::LoadOptions& options = {}, Subresources subresources = Subresources::All);

    // Same, for a request with a method and body (a submitted form).
    static std::expected<std::unique_ptr<Page>, std::string>
    load(const net::Request& request, layout::FontProvider& fonts, const layout::Viewport& viewport,
         const net::LoadOptions& options = {}, Subresources subresources = Subresources::All);

    // Builds a page from an already loaded response (e.g. stdin, built-in pages).
    static std::unique_ptr<Page> fromResponse(net::Response response, layout::FontProvider& fonts,
                                              const layout::Viewport& viewport, Subresources subresources = Subresources::All,
                                              const net::LoadOptions& options = {});

    // Images the page shows but hasn't loaded (with Subresources::Stylesheets).
    // Fetch them with fetchImages() on any thread, then hand them to addImages().
    const std::vector<std::string>& pendingImageUrls() const { return m_pendingImageUrls; }
    static ImageMap fetchImages(const std::vector<std::string>& urls, const net::LoadOptions& options = {});
    void addImages(ImageMap images); // re-runs layout

    ~Page();

    // Re-runs layout and painting for a new viewport size.
    void setViewport(const layout::Viewport& viewport);

    const net::URL& url() const { return m_response.url; }
    const net::Response& response() const { return m_response; }
    const std::string& source() const { return m_source; }
    const std::string& encoding() const { return m_encoding; }
    const std::string& title() const { return m_title; }
    const dom::Document& document() const { return *m_document; }
    const css::StyledNode* styledRoot() const { return m_styled.get(); }
    const layout::LayoutBox* layoutRoot() const { return m_layout.get(); }
    // What to draw: in device pixels, i.e. scaled by zoom x device scale.
    const paint::DisplayList& displayList() const { return m_zoom * m_deviceScale == 1 ? m_displayList : m_scaledList; }
    // Height of the page in window units (CSS px x zoom).
    float contentHeight() const { return m_displayList.height * m_zoom; }

    // Page zoom (1 = 100%), the screen's device pixels per window unit (2 on
    // a high-DPI screen) and the viewport in window units. Coordinates passed
    // to and returned from the page are in window units: CSS px x zoom.
    void setZoom(float zoom, float deviceScale, const layout::Viewport& window);
    float zoom() const { return m_zoom; }
    const Timings& timings() const { return m_timings; }
    bool quirksMode() const { return m_quirksMode; }

    // The link under page point (x, y), if any. `scrollY` is how far the page
    // is scrolled, for position: fixed boxes, which don't move.
    std::optional<net::URL> linkAt(float x, float y, float scrollY = 0) const;

    // Every place `query` appears in the page's text (case-insensitive), in
    // reading order. Rectangles are in page coordinates, except for matches in
    // position: fixed boxes, which are in viewport coordinates.
    struct TextMatch {
        layout::Rect rect;
        bool fixed = false;
    };
    std::vector<TextMatch> findText(std::string_view query) const;

    // --- Text selection ------------------------------------------------------
    // A place in the page's text: a text item of the display list and a byte
    // offset into it. Items are in painting order, which is document order
    // except for positioned boxes.
    struct TextPosition {
        size_t item = 0;
        size_t offset = 0;
        friend auto operator<=>(const TextPosition&, const TextPosition&) = default;
    };
    // The text position nearest to the point (page coordinates).
    std::optional<TextPosition> textPositionAt(float x, float y, float scrollY) const;
    void setSelection(TextPosition anchor, TextPosition focus);
    void clearSelection() { m_selection.reset(); }
    bool selectWordAt(float x, float y, float scrollY);
    void selectAll();
    bool hasSelection() const;
    std::string selectedText() const;
    // Highlight rectangles for the selection (same coordinates as findText).
    std::vector<TextMatch> selectionRects() const;

    // Where to scroll for "#fragment": the element with that id (or <a name>).


    // --- :hover --------------------------------------------------------------
    // The pointer moved to (x, y) in page coordinates (x < 0: it left the
    // page). Restyles what :hover rules affect; true if the page changed.
    bool hover(float x, float y, float scrollY);

    // --- Forms -------------------------------------------------------------
    // Form controls keep their current value here, not in the DOM. Any
    // change repaints (the display list is rebuilt; layout stays).

    enum class FormEffect { None, Changed, Submit, OpenSelect };
    struct Interaction {
        Interaction(FormEffect e = FormEffect::None) : effect(e) {}
        FormEffect effect = FormEffect::None;
        std::optional<net::Request> request;   // Submit: what to load
        bool newTab = false;                   // Submit: target=_blank
        bool prevented = false;                // a script cancelled the click (no default action)
        const dom::Element* select = nullptr;  // OpenSelect: show its options
    };
    enum class EditKey { Backspace, Delete, Left, Right, Home, End, Enter, Space, Up, Down };

    // A click at page point (x, y): focuses fields, toggles checkboxes,
    // submits forms... Returns None if no form control was hit (the caller
    // then checks for links).
    Interaction click(float x, float y, float scrollY = 0);
    Interaction typeText(std::string_view text); // into the focused field
    Interaction editKey(EditKey key);
    bool focusNextControl(bool forward); // Tab / Shift+Tab
    void blur();

    const dom::Element* focusedControl() const;
    bool focusedControlTakesText() const;                       // a text field or textarea
    bool isTextControlAt(float x, float y, float scrollY = 0) const; // for the I-beam cursor
    std::optional<layout::Rect> elementRect(const dom::Element& element) const // border box
    {
        auto r = cssElementRect(element);
        if (r)
            *r = { r->x * m_zoom, r->y * m_zoom, r->width * m_zoom, r->height * m_zoom };
        return r;
    }
    std::optional<float> anchorPosition(std::string_view fragment) const
    {
        auto y = cssAnchorPosition(fragment);
        return y ? std::optional<float>(*y * m_zoom) : std::nullopt;
    }
    const dom::Element* elementById(std::string_view id) const;

    std::vector<std::string> selectOptions(const dom::Element& select) const;
    int selectedIndex(const dom::Element& select) const;
    void chooseOption(const dom::Element& select, int index);

    // The request a form submission makes (method, action, encoding), as
    // the HTML standard describes; nullopt if the form can't be submitted.
    std::optional<net::Request> submitForm(const dom::Element& form, const dom::Element* submitter) const;

    // --- Scripts ------------------------------------------------------------
    // JavaScript runs in pages unless turned off (for every page from then on).
    static void setScriptingEnabled(bool enabled);
    // Where localStorage is kept between runs (one file per site); empty
    // keeps it in memory only.
    static void setStorageDirectory(std::filesystem::path directory);
    static bool scriptingEnabled();
    // Runs JavaScript in the page (for tests and tools): the result as
    // console.log shows it, strings quoted.
    std::expected<std::string, std::string> evaluateScript(std::string_view source);
    bool hasScripting() const { return m_engine != nullptr; }
    // Fires an event (it bubbles); false if a script prevented the default.
    bool dispatchEvent(const dom::Node* target, const std::string& type);
    // Timers (setTimeout, setInterval, requestAnimationFrame): runs the due
    // ones, and says when the next is due (ms).
    int runTimers();
    std::optional<double> nextTimer();
    // fetch()/XMLHttpRequest results that arrived: hands them to the page's
    // scripts. How many.
    int deliverFetches();
    bool fetchesPending() const;
    // Called (from another thread) when a request finishes, so the window
    // wakes up to deliver it.
    void setFetchWake(std::function<void()> wake);
    // After scripts ran outside of loading (events, timers): restyles and
    // lays the page out again if they changed the document. True if so.
    bool afterScripts();
    // A navigation a script asked for (location.href = ...), taken once.
    std::optional<net::Request> takeNavigation();
    // Scrolling: the window tells the page where it is; scripts can ask to move.
    void setScrollPosition(float y) { m_scrollY = y; }
    std::optional<float> takeScrollRequest();

private:
    friend class PageScriptHost;
    Page(layout::FontProvider& fonts, const layout::Viewport& viewport);
    void runScripts(bool fetch, const net::LoadOptions& options);
    // Styles (and layout, if asked) up to date for a script's question.
    void flushForScripts(bool needLayout);
    std::optional<net::Request> submitWithEvent(const dom::Element& form, const dom::Element* submitter);

    void build(Subresources subresources, const net::LoadOptions& options);
    void repaint();
    std::vector<const dom::Element*> m_hoverChain;
    std::optional<layout::Rect> cssElementRect(const dom::Element& element) const;
    std::optional<float> cssAnchorPosition(std::string_view fragment) const;
    void updateScaledList();
    float m_zoom = 1, m_deviceScale = 1;
    layout::Viewport m_windowViewport { 0, 0 }; // as given to setViewport/setZoom (window units)
    paint::DisplayList m_scaledList;
    std::optional<std::pair<TextPosition, TextPosition>> m_selection; // anchor, focus
    // The selection in order, if it's still valid for the display list.
    std::optional<std::pair<TextPosition, TextPosition>> orderedSelection() const;
    const dom::Node* hitNode(float x, float y, float scrollY) const;
    Interaction activate(const dom::Element& control);
    void loadStylesheets(bool fetch, const net::LoadOptions& options);
    // Scripts add and remove <style> and <link>: rebuilds the style
    // resolver when the page's stylesheets changed (new links download in
    // the background and fire load/error). True if styles changed.
    // fireEvents: false while a script is running (getComputedStyle...).
    bool refreshStylesheets(bool fireEvents = true);
    std::shared_ptr<const css::Stylesheet> parseSheet(const std::string& css, const net::URL* base);
    std::unordered_map<std::string, std::shared_ptr<const css::Stylesheet>> m_sheetCache; // by key
    std::unordered_set<std::string> m_sheetsLoading, m_sheetsFailed;
    std::vector<std::string> m_sheetKeys; // the resolver's sheets, in order
    std::unordered_set<const dom::Element*> m_linksDone; // got load/error
    std::vector<std::unique_ptr<css::StyleResolver>> m_retiredResolvers; // until restyled
    bool m_loadSubresources = false;
    void collectImages();
    void loadFonts(const net::LoadOptions& options);
    std::vector<css::FontFace> m_fontFaces; // from every stylesheet
    bool m_imageDocument = false;           // the response is an image, shown on its own
    void installImages(ImageMap images);
    void relayout();

    layout::FontProvider& m_fonts;
    layout::Viewport m_viewport;
    net::Response m_response;
    std::string m_source;
    std::string m_encoding;
    std::string m_title;
    std::unique_ptr<dom::Document> m_document;
    std::unique_ptr<css::StyleResolver> m_resolver;
    std::unique_ptr<css::StyledNode> m_styled;
    std::unique_ptr<layout::LayoutBox> m_layout;
    std::unique_ptr<PageImages> m_images;
    std::unique_ptr<PageForms> m_forms;
    std::vector<std::string> m_pendingImageUrls;
    paint::DisplayList m_displayList;
    Timings m_timings;
    bool m_quirksMode = false;

    // Scripts. Declared last: destroyed first (bindings before the engine).
    net::CookieJar* m_cookieJar = nullptr;
    uint64_t m_styledVersion = 0;   // document version the styled tree reflects
    uint64_t m_renderedVersion = 0; // ... and the layout
    float m_scrollY = 0;
    std::optional<float> m_scrollRequest;
    std::optional<net::Request> m_navigation;
    std::unique_ptr<script::Engine> m_engine;
    std::unique_ptr<PageScriptHost> m_scriptHost;
    std::unique_ptr<script::DomBindings> m_bindings;

    // Requests from scripts, running in the background.
    struct FetchResult {
        enum class Kind { Fetch, Import, Script, Stylesheet };
        double id;
        std::string json; // Script: its source
        Kind kind = Kind::Fetch;
        bool failed = false; // Script: couldn't be downloaded
    };
    void startFetch(double id, const script::FetchRequest& request);
    // A finished background job: hand it over and wake the window.
    void finishBackground(FetchResult result);
    // Scripts that scripts add (<script src> downloads in the background).
    void scriptInserted(dom::Element& script);
    std::unordered_map<double, dom::Element*> m_pendingScripts;
    double m_nextScript = 0;
    int m_inlineModules = 0;
    struct ModuleCache;
    std::shared_ptr<ModuleCache> m_modules;
    net::LoadOptions m_fetchOptions;
    mutable std::mutex m_fetchMutex;
    std::vector<FetchResult> m_fetchResults;
    std::function<void()> m_fetchWake;
    std::atomic<int> m_fetchRunning { 0 };
    std::vector<std::jthread> m_fetchThreads; // last: stopped and joined first
};

} // namespace talon
