#include <string>

#include "Test.h"
#include "talon/text/Encoding.h"

using namespace talon::text;

int main()
{
    using test::expect;
    using test::expectEqual;

    expectEqual("latin1 label", normalizeEncodingLabel(" ISO-8859-1 "), "windows-1252");
    expectEqual("utf8 label", normalizeEncodingLabel("UTF8"), "utf-8");
    expectEqual("unknown label", normalizeEncodingLabel("shift_jis"), "");

    expectEqual("windows-1252 to utf-8", decodeToUtf8("caf\xE9 \x80 \x93", "windows-1252"),
                "caf\xC3\xA9 \xE2\x82\xAC \xE2\x80\x9C");
    expectEqual("utf-8 BOM stripped", decodeToUtf8("\xEF\xBB\xBFhi", "utf-8"), "hi");
    expectEqual("valid utf-8 kept", decodeToUtf8("\xC3\xA9\xF0\x9F\x90\xA6", "utf-8"), "\xC3\xA9\xF0\x9F\x90\xA6");
    expectEqual("invalid byte replaced", decodeToUtf8("a\xFF" "b", "utf-8"), "a\xEF\xBF\xBD" "b");
    expectEqual("truncated sequence", decodeToUtf8("a\xE2\x82", "utf-8"), "a\xEF\xBF\xBD");
    expectEqual("surrogate rejected", decodeToUtf8("\xED\xA0\x80", "utf-8"),
                "\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD");
    expectEqual("overlong rejected", decodeToUtf8("\xC0\xAF", "utf-8"), "\xEF\xBF\xBD\xEF\xBF\xBD");

    expect("valid utf-8", isValidUtf8("plain \xC3\xA9"));
    expect("invalid utf-8", !isValidUtf8("caf\xE9"));

    expectEqual("BOM wins", detectHtmlEncoding("\xEF\xBB\xBF<p>", "iso-8859-1"), "utf-8");
    expectEqual("HTTP charset", detectHtmlEncoding("<p>caf\xC3\xA9", "latin1"), "windows-1252");
    expectEqual("meta charset", detectHtmlEncoding("<html><head><meta charset=\"ISO-8859-1\">"), "windows-1252");
    expectEqual("meta http-equiv",
                detectHtmlEncoding("<meta http-equiv=\"Content-Type\" content=\"text/html; charset=utf-8\">"),
                "utf-8");
    expectEqual("charset outside meta ignored", detectHtmlEncoding("<p>charset=latin1</p>"), "utf-8");
    expectEqual("guess from bytes", detectHtmlEncoding("<p>caf\xE9</p>"), "windows-1252");

    return test::summary("encoding");
}
