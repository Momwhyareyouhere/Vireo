#include <optional>
#include <string>

#include "Test.h"
#include "talon/net/URL.h"

using talon::net::URL;

namespace {

std::string resolve(std::string_view input, std::string_view base = {})
{
    std::optional<URL> baseUrl;
    if (!base.empty())
        baseUrl = URL::parse(base);
    auto url = URL::parse(input, baseUrl ? &*baseUrl : nullptr);
    return url ? url->serialize() : "<invalid>";
}

} // namespace

int main()
{
    using test::expectEqual;

    // Absolute URLs
    expectEqual("adds root path", resolve("http://example.com"), "http://example.com/");
    expectEqual("lowercases scheme and host", resolve("HTTPS://Example.COM/Path"), "https://example.com/Path");
    expectEqual("drops default port", resolve("https://a.com:443/"), "https://a.com/");
    expectEqual("keeps other port", resolve("http://a.com:8080/x"), "http://a.com:8080/x");
    expectEqual("dot segments", resolve("https://a.com/a/../b/./c"), "https://a.com/b/c");
    expectEqual("dots above root", resolve("https://a.com/../../x"), "https://a.com/x");
    expectEqual("trailing ..", resolve("https://a.com/x/.."), "https://a.com/");
    expectEqual("trailing .", resolve("https://a.com/x/."), "https://a.com/x/");
    expectEqual("query without path", resolve("https://a.com?x=1"), "https://a.com/?x=1");
    expectEqual("query and fragment", resolve("https://a.com/p?q=1#frag"), "https://a.com/p?q=1#frag");
    expectEqual("percent-encodes spaces", resolve("https://a.com/a b?q=x y#f g"), "https://a.com/a%20b?q=x%20y#f%20g");
    expectEqual("trims whitespace", resolve("  https://a.com/x \n"), "https://a.com/x");
    expectEqual("removes newlines", resolve("https://a.c\nom/x"), "https://a.com/x");
    expectEqual("drops userinfo", resolve("http://user:pw@a.com/"), "http://a.com/");
    expectEqual("IPv6 host", resolve("http://[::1]:8080/"), "http://[::1]:8080/");
    expectEqual("backslashes", resolve("http:\\\\a.com\\x\\y"), "http://a.com/x/y");
    expectEqual("file URL", resolve("file:///home/user/x.html"), "file:///home/user/x.html");
    expectEqual("mailto", resolve("mailto:someone@example.com"), "mailto:someone@example.com");
    expectEqual("javascript", resolve("javascript:alert(1)"), "javascript:alert(1)");

    // Invalid URLs
    expectEqual("relative without base", resolve("foo/bar"), "<invalid>");
    expectEqual("empty host", resolve("http:///"), "<invalid>");
    expectEqual("port too big", resolve("http://a.com:99999/"), "<invalid>");
    expectEqual("non-numeric port", resolve("http://a.com:8x/"), "<invalid>");
    expectEqual("space in host", resolve("http://a b.com/"), "<invalid>");

    // Relative URLs
    const char* base = "https://a.com/dir/page.html?x=1#old";
    expectEqual("sibling file", resolve("other.html", base), "https://a.com/dir/other.html");
    expectEqual("parent dir", resolve("../up", base), "https://a.com/up");
    expectEqual("absolute path", resolve("/root", base), "https://a.com/root");
    expectEqual("scheme-relative", resolve("//cdn.com/x.js", base), "https://cdn.com/x.js");
    expectEqual("query only", resolve("?q=2", base), "https://a.com/dir/page.html?q=2");
    expectEqual("fragment only", resolve("#top", base), "https://a.com/dir/page.html?x=1#top");
    expectEqual("empty string", resolve("", base), "https://a.com/dir/page.html?x=1");
    expectEqual("other absolute", resolve("http://b.com", base), "http://b.com/");
    expectEqual("dot", resolve(".", base), "https://a.com/dir/");
    expectEqual("keeps base port", resolve("x", "http://a.com:81/"), "http://a.com:81/x");
    expectEqual("fragment on opaque", resolve("#x", "mailto:a@b.c"), "mailto:a@b.c#x");

    // Accessors
    auto url = URL::parse("https://[::1]:8443/a/b?c=d#e");
    test::expect("parses", url.has_value());
    if (url) {
        expectEqual("port", url->port(), 8443);
        expectEqual("pathAndQuery", url->pathAndQuery(), "/a/b?c=d");
        expectEqual("hostAndPort", url->hostAndPort(), "[::1]:8443");
        expectEqual("hostForConnecting", url->hostForConnecting(), "::1");
        expectEqual("no fragment", url->serialize(false), "https://[::1]:8443/a/b?c=d");
    }
    expectEqual("default https port", URL::parse("https://a.com/")->port(), 443);
    expectEqual("percentDecode", talon::net::percentDecode("a%20b%zz%4"), "a b%zz%4");

    return test::summary("url");
}
