#pragma once

#include <expected>
#include <memory>
#include <optional>
#include <string>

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
    struct Timings {
        double load = 0, parse = 0, stylesheets = 0, style = 0, images = 0, layout = 0, paint = 0;
        size_t imageCount = 0;
    };

    // Fetches `url` (following redirects) and builds the page.
    static std::expected<std::unique_ptr<Page>, std::string>
    load(const net::URL& url, layout::FontProvider& fonts, const layout::Viewport& viewport);

    // Builds a page from an already loaded response (e.g. stdin, built-in
    // pages). With loadSubresources, also fetches stylesheets and images.
    static std::unique_ptr<Page> fromResponse(net::Response response, layout::FontProvider& fonts,
                                              const layout::Viewport& viewport, bool loadSubresources = true);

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

    // The link under page point (x, y), if any.
    std::optional<net::URL> linkAt(float x, float y) const;

    // Where to scroll for "#fragment": the element with that id (or <a name>).
    std::optional<float> anchorPosition(std::string_view fragment) const;

private:
    Page(layout::FontProvider& fonts, const layout::Viewport& viewport);

    void build(bool loadSubresources);
    void loadStylesheets(bool fetch);
    void loadImages();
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
    paint::DisplayList m_displayList;
    Timings m_timings;
};

} // namespace talon
