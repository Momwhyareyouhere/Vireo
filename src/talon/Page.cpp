#include "talon/Page.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <chrono>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <iostream>

#include "talon/html/Parser.h"
#include "talon/svg/Svg.h"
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

// A stylesheet in document order: inline text, or a URL to fetch.
struct SheetSource {
    std::string text;
    std::optional<net::URL> url;
};

void gatherStylesheets(const dom::Node& node, const net::URL& base, std::vector<SheetSource>& out)
{
    if (node.isElement()) {
        const auto& element = static_cast<const dom::Element&>(node);
        if (element.tagName() == "style") {
            out.push_back({ textContent(element), std::nullopt });
        } else if (element.tagName() == "link") {
            const std::string* rel = element.getAttribute("rel");
            const std::string* href = element.getAttribute("href");
            const std::string* media = element.getAttribute("media");
            bool isStylesheet = rel && rel->find("stylesheet") != std::string::npos && rel->find("alternate") == std::string::npos;
            bool isPrint = media && media->find("print") != std::string::npos && media->find("screen") == std::string::npos;
            if (isStylesheet && href && !isPrint) {
                if (auto url = net::URL::parse(*href, &base))
                    out.push_back({ {}, std::move(*url) });
            }
        }
    }
    for (const auto& child : node.children())
        gatherStylesheets(*child, base, out);
}

// The URL an <img> shows: src, or else the first srcset candidate.
std::optional<std::string> imageSource(const dom::Element& img)
{
    if (const std::string* src = img.getAttribute("src"); src && !src->empty())
        return *src;
    if (const std::string* srcset = img.getAttribute("srcset")) {
        std::string_view candidates = *srcset;
        size_t start = candidates.find_first_not_of(" \t\n");
        if (start == std::string_view::npos)
            return std::nullopt;
        size_t end = candidates.find_first_of(" \t\n,", start);
        return std::string(candidates.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start));
    }
    return std::nullopt;
}

// Runs fn(i) for i in [0, count) on a few threads.
template <typename Fn>
void parallelFor(size_t count, Fn fn)
{
    std::atomic<size_t> next { 0 };
    auto worker = [&] {
        for (size_t i = next++; i < count; i = next++)
            fn(i);
    };
    std::vector<std::jthread> threads;
    size_t workers = std::min<size_t>(std::max(1u, std::thread::hardware_concurrency()), count);
    for (size_t t = 1; t < workers; ++t)
        threads.emplace_back(worker);
    if (count > 0)
        worker();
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
const dom::Node* hitTest(const layout::LayoutBox& box, float x, float y, float scrollY)
{
    if (box.fixed) { // laid out in viewport coordinates
        y -= scrollY;
        scrollY = 0;
    }
    if (box.kind == layout::LayoutBox::Kind::InlineRun) {
        for (const auto& line : box.lines) {
            for (const auto& f : line.fragments) {
                if (!contains(f.rect, x, y))
                    continue;
                if (f.box) {
                    if (auto inner = hitTest(*f.box, x, y, scrollY))
                        return inner;
                }
                return f.node;
            }
        }
        return nullptr;
    }
    // Positioned boxes paint on top, so they're hit first.
    for (bool positionedPass : { true, false }) {
        for (auto it = box.children.rbegin(); it != box.children.rend(); ++it) {
            if ((*it)->outOfFlow != positionedPass)
                continue;
            if (auto inner = hitTest(**it, x, y, scrollY))
                return inner;
        }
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

class PageImages final : public layout::ImageSource {
public:
    explicit PageImages(net::URL base) : m_base(std::move(base)) {}

    std::shared_ptr<const gfx::Image> image(const dom::Element& img) const override
    {
        auto it = m_elements.find(&img);
        return it == m_elements.end() ? nullptr : find(it->second);
    }

    std::shared_ptr<const gfx::Image> backgroundImage(std::string_view cssValue) const override
    {
        auto url = resolveCss(cssValue);
        return url ? find(*url) : nullptr;
    }

    // URL of a CSS url() value, resolved against the page.
    std::optional<std::string> resolveCss(std::string_view cssValue) const
    {
        if (cssValue.empty() || cssValue == "none")
            return std::nullopt;
        auto raw = css::cssUrl(cssValue);
        if (!raw)
            return std::nullopt;
        auto url = net::URL::parse(*raw, &m_base);
        return url ? std::optional<std::string>(url->serialize(false)) : std::nullopt;
    }

    std::shared_ptr<const gfx::Image> find(const std::string& url) const
    {
        auto it = m_images.find(url);
        return it == m_images.end() ? nullptr : it->second;
    }

    net::URL m_base;
    std::unordered_map<const dom::Element*, std::string> m_elements; // <img> -> URL
    std::unordered_map<std::string, std::shared_ptr<const gfx::Image>> m_images;
};

Page::Page(layout::FontProvider& fonts, const layout::Viewport& viewport)
    : m_fonts(fonts)
    , m_viewport(viewport)
{
}

Page::~Page() = default;

std::optional<float> Page::anchorPosition(std::string_view fragment) const
{
    if (!m_layout || fragment.empty())
        return std::nullopt;
    if (fragment == "top")
        return 0.f;
    return findAnchor(*m_layout, fragment);
}

std::expected<std::unique_ptr<Page>, std::string>
Page::load(const net::URL& url, layout::FontProvider& fonts, const layout::Viewport& viewport,
           const net::LoadOptions& options, Subresources subresources)
{
    auto start = Clock::now();
    auto response = net::load(url, options);
    if (!response)
        return std::unexpected(response.error());
    double loadMs = millisecondsSince(start);
    auto page = fromResponse(std::move(*response), fonts, viewport, subresources, options);
    page->m_timings.load = loadMs;
    return page;
}

std::unique_ptr<Page> Page::fromResponse(net::Response response, layout::FontProvider& fonts,
                                         const layout::Viewport& viewport, Subresources subresources,
                                         const net::LoadOptions& options)
{
    std::unique_ptr<Page> page(new Page(fonts, viewport));
    page->m_response = std::move(response);
    page->build(subresources, options);
    return page;
}

void Page::build(Subresources subresources, const net::LoadOptions& options)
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

    // No <!DOCTYPE html>: browsers use "quirks mode", where (among other
    // old behaviors) tables don't inherit text alignment and fonts.
    bool standards = false;
    for (const auto& child : m_document->children()) {
        if (child->type() == dom::NodeType::DocumentType)
            standards = static_cast<const dom::DocumentType&>(*child).name() == "html";
    }
    m_quirksMode = !standards;
    if (m_quirksMode) {
        m_resolver->addStylesheet(css::parseStylesheet(
                                      "table { white-space: normal; line-height: normal; font-weight: normal; font-size: medium;"
                                      " font-variant: normal; font-style: normal; text-align: start }"),
                                  css::Origin::UserAgent);
    }
    loadStylesheets(subresources != Subresources::None, options);
    m_timings.stylesheets = millisecondsSince(start);

    start = Clock::now();
    m_styled = m_resolver->resolve(*m_document);
    m_timings.style = millisecondsSince(start);

    start = Clock::now();
    m_images = std::make_unique<PageImages>(m_response.url);
    collectImages();
    if (subresources == Subresources::All)
        installImages(fetchImages(m_pendingImageUrls, options));
    m_timings.images = millisecondsSince(start);

    relayout();
}

void Page::loadStylesheets(bool fetch, const net::LoadOptions& options)
{
    std::vector<SheetSource> sources;
    gatherStylesheets(*m_document, m_response.url, sources);

    std::vector<net::URL> urls;
    for (const auto& source : sources) {
        if (source.url && fetch)
            urls.push_back(*source.url);
    }
    auto responses = net::loadAll(urls, options); // all at once, in parallel

    size_t next = 0;
    for (const auto& source : sources) {
        if (!source.url) {
            m_resolver->addStylesheet(css::parseStylesheet(source.text));
            continue;
        }
        if (!fetch)
            continue;
        auto& css = responses[next++];
        if (!css || css->status >= 400) {
            std::cerr << "vireo: stylesheet " << source.url->serialize() << ": " << (css ? css->reason : css.error()) << "\n";
            continue;
        }
        std::string encoding = text::normalizeEncodingLabel(css->charset());
        auto sheet = css::parseStylesheet(text::decodeToUtf8(css->body, encoding.empty() ? "utf-8" : encoding));
        // url(...) in a stylesheet is relative to the stylesheet, not the page.
        const net::URL& base = css->url;
        css::rewriteUrls(sheet, [&](std::string_view raw) {
            auto absolute = net::URL::parse(raw, &base);
            return absolute ? absolute->serialize() : std::string(raw);
        });
        m_resolver->addStylesheet(std::move(sheet));
    }
}

void Page::collectImages()
{
    constexpr size_t kMaxImages = 300;
    std::vector<std::string> urls;
    std::unordered_set<std::string> seen;
    auto want = [&](const std::string& url) {
        if (urls.size() < kMaxImages && seen.insert(url).second)
            urls.push_back(url);
    };

    // Only rendered elements: display:none subtrees aren't in the styled tree.
    auto walk = [&](auto& self, const css::StyledNode& node) -> void {
        if (node.node->isElement()) {
            const auto& element = static_cast<const dom::Element&>(*node.node);
            if (element.tagName() == "img") {
                if (auto src = imageSource(element)) {
                    if (auto url = net::URL::parse(*src, &m_response.url)) {
                        m_images->m_elements[&element] = url->serialize(false);
                        want(url->serialize(false));
                    }
                }
            }
            if (const std::string* background = node.style.get("background-image")) {
                if (auto url = m_images->resolveCss(*background))
                    want(*url);
            }
        }
        for (const auto& child : node.children)
            self(self, *child);
    };
    if (m_styled)
        walk(walk, *m_styled);
    m_pendingImageUrls = std::move(urls);
}

Page::ImageMap Page::fetchImages(const std::vector<std::string>& urls, const net::LoadOptions& options)
{
    std::vector<net::URL> parsed;
    for (const auto& url : urls)
        parsed.push_back(*net::URL::parse(url));
    auto responses = net::loadAll(parsed, options);

    std::vector<std::shared_ptr<const gfx::Image>> decoded(responses.size());
    parallelFor(responses.size(), [&](size_t i) {
        if (options.stop.stop_requested() || !responses[i] || responses[i]->status >= 400)
            return;
        const std::string& body = responses[i]->body;
        if (auto image = gfx::decodeImage(body))
            decoded[i] = std::make_shared<const gfx::Image>(std::move(*image));
        else if (svg::looksLikeSvg(body))
            decoded[i] = svg::decodeSvgImage(body);
    });

    ImageMap images;
    for (size_t i = 0; i < urls.size(); ++i) {
        if (decoded[i])
            images[urls[i]] = std::move(decoded[i]);
    }
    return images;
}

void Page::installImages(ImageMap images)
{
    for (auto& [url, image] : images) {
        if (m_images->m_images.emplace(url, std::move(image)).second)
            ++m_timings.imageCount;
    }
    m_pendingImageUrls.clear();
}

void Page::addImages(ImageMap images)
{
    installImages(std::move(images));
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
    m_layout = layout::layoutDocument(*m_styled, m_viewport, m_fonts, m_images.get());
    m_timings.layout = millisecondsSince(start);

    start = Clock::now();
    m_displayList = paint::buildDisplayList(*m_layout, m_fonts, m_images.get());
    m_timings.paint = millisecondsSince(start);
}

void Page::setViewport(const layout::Viewport& viewport)
{
    if (viewport.width == m_viewport.width && viewport.height == m_viewport.height)
        return;
    m_viewport = viewport;
    relayout();
}

std::vector<Page::TextMatch> Page::findText(std::string_view query) const
{
    std::vector<TextMatch> matches;
    if (query.empty())
        return matches;
    auto lower = [](std::string_view s) {
        std::string out(s);
        for (char& c : out)
            c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
        return out;
    };
    std::string needle = lower(query);
    for (const auto& item : m_displayList.items) {
        if (item.kind != paint::DisplayItem::Kind::Text || !item.font)
            continue;
        std::string haystack = lower(item.text);
        for (size_t pos = haystack.find(needle); pos != std::string::npos; pos = haystack.find(needle, pos + needle.size())) {
            float x = item.x + item.font->measure(std::string_view(item.text).substr(0, pos));
            float width = item.font->measure(std::string_view(item.text).substr(pos, needle.size()));
            float top = item.baseline - item.font->ascent();
            matches.push_back({ { x, top, width, item.font->ascent() + item.font->descent() }, item.fixed });
        }
    }
    std::stable_sort(matches.begin(), matches.end(), [](const TextMatch& a, const TextMatch& b) {
        if (std::abs(a.rect.y - b.rect.y) > 2)
            return a.rect.y < b.rect.y;
        return a.rect.x < b.rect.x;
    });
    return matches;
}

std::optional<net::URL> Page::linkAt(float x, float y, float scrollY) const
{
    if (!m_layout)
        return std::nullopt;
    for (const dom::Node* node = hitTest(*m_layout, x, y, scrollY); node; node = node->parent()) {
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
