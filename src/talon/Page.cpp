#include "talon/Page.h"

#include <chrono>
#include <iostream>

#include "talon/html/Parser.h"
#include "talon/text/Encoding.h"

namespace talon {

namespace {

using Clock = std::chrono::steady_clock;

double millisecondsSince(Clock::time_point start)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

std::string textContent(const dom::Node& node)
{
    std::string text;
    for (const auto& child : node.children()) {
        if (child->isText())
            text += static_cast<const dom::Text&>(*child).data();
    }
    return text;
}

std::string escapeHtml(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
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

// Adds <style> blocks and <link rel=stylesheet> files in document order.
void collectStylesheets(const dom::Node& node, const net::URL& base, css::StyleResolver& resolver)
{
    if (node.isElement()) {
        const auto& element = static_cast<const dom::Element&>(node);
        if (element.tagName() == "style") {
            resolver.addStylesheet(css::parseStylesheet(textContent(element)));
        } else if (element.tagName() == "link") {
            const std::string* rel = element.getAttribute("rel");
            const std::string* href = element.getAttribute("href");
            const std::string* media = element.getAttribute("media");
            bool isStylesheet = rel && rel->find("stylesheet") != std::string::npos && rel->find("alternate") == std::string::npos;
            bool isPrint = media && media->find("print") != std::string::npos && media->find("screen") == std::string::npos;
            if (isStylesheet && href && !isPrint) {
                auto url = net::URL::parse(*href, &base);
                auto css = url ? net::load(*url) : std::unexpected(std::string("invalid URL"));
                if (css && css->status < 400) {
                    std::string encoding = text::normalizeEncodingLabel(css->charset());
                    resolver.addStylesheet(css::parseStylesheet(text::decodeToUtf8(css->body, encoding.empty() ? "utf-8" : encoding)));
                } else {
                    std::cerr << "vireo: stylesheet " << *href << ": " << (css ? css->reason : css.error()) << "\n";
                }
            }
        }
    }
    for (const auto& child : node.children())
        collectStylesheets(*child, base, resolver);
}

const dom::Element* findElement(const dom::Node& node, std::string_view tag)
{
    if (node.isElement() && static_cast<const dom::Element&>(node).tagName() == tag)
        return static_cast<const dom::Element*>(&node);
    for (const auto& child : node.children()) {
        if (auto found = findElement(*child, tag))
            return found;
    }
    return nullptr;
}

std::string collapseWhitespace(std::string_view text)
{
    std::string out;
    bool space = false;
    for (char c : text) {
        if (c == ' ' || c == '\n' || c == '\t' || c == '\r' || c == '\f') {
            space = !out.empty();
        } else {
            if (space)
                out += ' ';
            out += c;
            space = false;
        }
    }
    return out;
}

bool contains(const layout::Rect& r, float x, float y)
{
    return x >= r.x && x < r.right() && y >= r.y && y < r.bottom();
}

// The deepest DOM node painted at (x, y): text fragments first, then boxes.
const dom::Node* hitTest(const layout::LayoutBox& box, float x, float y)
{
    if (box.kind == layout::LayoutBox::Kind::InlineRun) {
        for (const auto& line : box.lines) {
            for (const auto& f : line.fragments) {
                if (!contains(f.rect, x, y))
                    continue;
                if (f.box) {
                    if (auto inner = hitTest(*f.box, x, y))
                        return inner;
                }
                return f.node;
            }
        }
        return nullptr;
    }
    for (auto it = box.children.rbegin(); it != box.children.rend(); ++it) {
        if (auto inner = hitTest(**it, x, y))
            return inner;
    }
    return contains(box.borderBox(), x, y) && box.styled ? box.styled->node : nullptr;
}

bool isAnchor(const dom::Node* node, std::string_view name)
{
    if (!node || !node->isElement())
        return false;
    const auto& e = static_cast<const dom::Element&>(*node);
    const std::string* id = e.getAttribute("id");
    const std::string* anchorName = e.tagName() == "a" ? e.getAttribute("name") : nullptr;
    return (id && *id == name) || (anchorName && *anchorName == name);
}

std::optional<float> findAnchor(const layout::LayoutBox& box, std::string_view name)
{
    if (box.styled && isAnchor(box.styled->node, name))
        return box.borderBox().y;
    for (const auto& line : box.lines) {
        for (const auto& f : line.fragments) {
            // Inline anchors (<span id=x>) have no box: check the text's ancestors.
            for (const dom::Node* n = f.node ? f.node->parent() : nullptr; n && n != (box.styled ? box.styled->node : nullptr); n = n->parent()) {
                if (isAnchor(n, name))
                    return line.rect.y;
            }
            if (f.box) {
                if (auto y = findAnchor(*f.box, name))
                    return y;
            }
        }
    }
    for (const auto& child : box.children) {
        if (auto y = findAnchor(*child, name))
            return y;
    }
    return std::nullopt;
}

} // namespace

std::optional<float> Page::anchorPosition(std::string_view fragment) const
{
    if (!m_layout || fragment.empty())
        return std::nullopt;
    if (fragment == "top")
        return 0.f;
    return findAnchor(*m_layout, fragment);
}

std::expected<std::unique_ptr<Page>, std::string>
Page::load(const net::URL& url, layout::FontProvider& fonts, const layout::Viewport& viewport)
{
    auto start = Clock::now();
    auto response = net::load(url);
    if (!response)
        return std::unexpected(response.error());
    double loadMs = millisecondsSince(start);
    auto page = fromResponse(std::move(*response), fonts, viewport);
    page->m_timings.load = loadMs;
    return page;
}

std::unique_ptr<Page> Page::fromResponse(net::Response response, layout::FontProvider& fonts,
                                         const layout::Viewport& viewport, bool loadStylesheets)
{
    std::unique_ptr<Page> page(new Page(fonts, viewport));
    page->m_response = std::move(response);
    page->build(loadStylesheets);
    return page;
}

void Page::build(bool loadStylesheets)
{
    std::string mime = m_response.mimeType();
    m_encoding = text::detectHtmlEncoding(m_response.body, m_response.charset());
    std::string decoded = text::decodeToUtf8(m_response.body, m_encoding);

    if (mime.empty() || mime == "text/html" || mime == "application/xhtml+xml") {
        m_source = std::move(decoded);
    } else if (mime.starts_with("text/") || mime.ends_with("json") || mime.ends_with("javascript") || mime.ends_with("xml")) {
        m_source = "<pre style='white-space: pre-wrap; font-family: monospace'>" + escapeHtml(decoded) + "</pre>";
    } else {
        m_source = "<p>Vireo can't display <b>" + escapeHtml(mime) + "</b> content yet.</p>";
    }

    auto start = Clock::now();
    m_document = html::Parser(m_source).parse();
    m_timings.parse = millisecondsSince(start);

    if (const dom::Element* title = findElement(*m_document, "title"))
        m_title = collapseWhitespace(textContent(*title));

    start = Clock::now();
    m_resolver = std::make_unique<css::StyleResolver>();
    if (loadStylesheets)
        collectStylesheets(*m_document, m_response.url, *m_resolver);
    m_timings.stylesheets = millisecondsSince(start);

    start = Clock::now();
    m_styled = m_resolver->resolve(*m_document);
    m_timings.style = millisecondsSince(start);

    relayout();
}

void Page::relayout()
{
    if (!m_styled) {
        m_layout.reset();
        m_displayList = {};
        return;
    }
    auto start = Clock::now();
    m_layout = layout::layoutDocument(*m_styled, m_viewport, m_fonts);
    m_timings.layout = millisecondsSince(start);

    start = Clock::now();
    m_displayList = paint::buildDisplayList(*m_layout, m_fonts);
    m_timings.paint = millisecondsSince(start);
}

void Page::setViewport(const layout::Viewport& viewport)
{
    if (viewport.width == m_viewport.width && viewport.height == m_viewport.height)
        return;
    m_viewport = viewport;
    relayout();
}

std::optional<net::URL> Page::linkAt(float x, float y) const
{
    if (!m_layout)
        return std::nullopt;
    for (const dom::Node* node = hitTest(*m_layout, x, y); node; node = node->parent()) {
        if (!node->isElement())
            continue;
        const auto& element = static_cast<const dom::Element&>(*node);
        if (element.tagName() != "a" && element.tagName() != "area")
            continue;
        if (const std::string* href = element.getAttribute("href"))
            return net::URL::parse(*href, &m_response.url);
    }
    return std::nullopt;
}

} // namespace talon
