// Cancellation, timeouts and two-stage page loading.

#include <atomic>
#include <chrono>
#include <thread>

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include "Test.h"
#include "talon/Page.h"
#include "talon/net/Loader.h"

using namespace talon;
using test::expect;
using test::expectEqual;
using Clock = std::chrono::steady_clock;

namespace {

// A server that accepts connections and never answers.
class SilentServer {
public:
    SilentServer()
    {
        m_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in address {};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ::bind(m_fd, reinterpret_cast<sockaddr*>(&address), sizeof address);
        ::listen(m_fd, 8);
        socklen_t length = sizeof address;
        ::getsockname(m_fd, reinterpret_cast<sockaddr*>(&address), &length);
        m_port = ntohs(address.sin_port);
    }
    ~SilentServer() { ::close(m_fd); }
    int port() const { return m_port; }

private:
    int m_fd = -1;
    int m_port = 0;
};

double secondsSince(Clock::time_point start)
{
    return std::chrono::duration<double>(Clock::now() - start).count();
}

class NullFonts final : public layout::FontProvider {
public:
    class NullFont final : public layout::Font {
    public:
        float measure(std::string_view t) const override { return static_cast<float>(t.size()) * 8; }
        float ascent() const override { return 12; }
        float descent() const override { return 4; }
        float lineSpacing() const override { return 20; }
        float size() const override { return 16; }
    };
    const layout::Font& font(const layout::FontDescription&) override { return m_font; }

private:
    NullFont m_font;
};

} // namespace

int main()
{
    SilentServer server;
    auto url = *net::URL::parse("http://127.0.0.1:" + std::to_string(server.port()) + "/");

    // --- Cancelling a stuck request returns quickly ---
    {
        std::stop_source stop;
        net::LoadOptions options;
        options.stop = stop.get_token();
        std::expected<net::Response, std::string> result = std::unexpected(std::string("not run"));
        auto start = Clock::now();
        std::jthread loader([&] { result = net::load(url, options); });
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        stop.request_stop();
        loader.join();
        double elapsed = secondsSince(start);
        expectEqual("stuck request is cancelled", result ? std::string("loaded?") : result.error(), url.serialize() + ": cancelled");
        expect("cancel is quick (< 0.6 s)", elapsed < 0.6);
    }

    // --- A silent server times out ---
    {
        net::LoadOptions options;
        options.timeout = std::chrono::milliseconds(300);
        auto start = Clock::now();
        auto result = net::load(url, options);
        double elapsed = secondsSince(start);
        expectEqual("timeout", result ? std::string("loaded?") : result.error(), url.serialize() + ": timed out");
        expect("timeout respected (< 1 s)", elapsed < 1.0);
    }

    // --- Already-stopped loads don't start ---
    {
        std::stop_source stop;
        stop.request_stop();
        net::LoadOptions options;
        options.stop = stop.get_token();
        auto results = net::loadAll({ url, url, *net::URL::parse("data:,x") }, options);
        bool allCancelled = true;
        for (const auto& r : results)
            allCancelled = allCancelled && !r && r.error() == "cancelled";
        expect("loadAll respects stop", allCancelled);
    }

    // --- Two-stage page: show first, add images later ---
    {
        NullFonts fonts;
        net::Response response;
        response.url = *net::URL::parse("https://test.example/");
        response.status = 200;
        response.headers.add("Content-Type", "text/html");
        response.body = "<p>text</p><img src='data:image/gif;base64,R0lGODlhAQABAIAAAP8AAAAAACwAAAAAAQABAAACAkQBADs='>"
                        "<img src='data:image/gif;base64,R0lGODlhAQABAIAAAP8AAAAAACwAAAAAAQABAAACAkQBADs='>"
                        "<div style='display:none'><img src='data:,hidden'></div>";
        auto page = Page::fromResponse(std::move(response), fonts, { 400, 300 }, Page::Subresources::Stylesheets);
        expectEqual("one pending image (duplicates merged, hidden skipped)", page->pendingImageUrls().size(), 1u);
        expectEqual("no images yet", page->timings().imageCount, 0u);

        auto images = Page::fetchImages(page->pendingImageUrls());
        expectEqual("fetched", images.size(), 1u);
        page->addImages(std::move(images));
        expectEqual("images added", page->timings().imageCount, 1u);
        expect("pending cleared", page->pendingImageUrls().empty());
        int imageItems = 0;
        for (const auto& item : page->displayList().items)
            imageItems += item.kind == paint::DisplayItem::Kind::Image;
        expectEqual("both <img> elements now paint", imageItems, 2);
    }

    return test::summary("loading");
}
