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

// A loaded web page and everything derived from it: DOM, styles, layout and
// display list. This is the engine's main entry point for a browser.
class Page {
public:
    // What to fetch besides the page itself.
    enum class Subresources { None, Stylesheets, All };

    using ImageMap = std::unordered_map<std::string, std::shared_ptr<const gfx::Image>>;

    struct Timings {
        double load = 0, parse = 0, stylesheets = 0, style = 0, images = 0, layout = 0, paint = 0;
        size_t imageCount = 0;
    };

    // Fetches `url` (following redirects) and builds the page.
    static std::expected<std::unique_ptr<Page>, std::string>
    load(const net::URL& url, layout::FontProvider& fonts, const layout::Viewport& viewport,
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

    // Where to scroll for "#fragment": the element with that id (or <a name>).
    std::optional<float> anchorPosition(std::string_view fragment) const;

private:
    Page(layout::FontProvider& fonts, const layout::Viewport& viewport);

    void build(Subresources subresources, const net::LoadOptions& options);
    void loadStylesheets(bool fetch, const net::LoadOptions& options);
    void collectImages();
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
    std::vector<std::string> m_pendingImageUrls;
    paint::DisplayList m_displayList;
    Timings m_timings;
    bool m_quirksMode = false;
};

} // namespace talon
