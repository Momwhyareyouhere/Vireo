#pragma once

#include <expected>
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

namespace talon {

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
        double load = 0, parse = 0, stylesheets = 0, style = 0, fonts = 0, images = 0, layout = 0, paint = 0;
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
    const paint::DisplayList& displayList() const { return m_displayList; }
    float contentHeight() const { return m_displayList.height; }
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
    std::optional<float> anchorPosition(std::string_view fragment) const;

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
    std::optional<layout::Rect> elementRect(const dom::Element& element) const; // border box
    const dom::Element* elementById(std::string_view id) const;

    std::vector<std::string> selectOptions(const dom::Element& select) const;
    int selectedIndex(const dom::Element& select) const;
    void chooseOption(const dom::Element& select, int index);

    // The request a form submission makes (method, action, encoding), as
    // the HTML standard describes; nullopt if the form can't be submitted.
    std::optional<net::Request> submitForm(const dom::Element& form, const dom::Element* submitter) const;

private:
    Page(layout::FontProvider& fonts, const layout::Viewport& viewport);

    void build(Subresources subresources, const net::LoadOptions& options);
    void repaint();
    std::vector<const dom::Element*> m_hoverChain;
    std::optional<std::pair<TextPosition, TextPosition>> m_selection; // anchor, focus
    // The selection in order, if it's still valid for the display list.
    std::optional<std::pair<TextPosition, TextPosition>> orderedSelection() const;
    const dom::Node* hitNode(float x, float y, float scrollY) const;
    Interaction activate(const dom::Element& control);
    void loadStylesheets(bool fetch, const net::LoadOptions& options);
    void collectImages();
    void loadFonts(const net::LoadOptions& options);
    std::vector<css::FontFace> m_fontFaces; // from every stylesheet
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
};

} // namespace talon
