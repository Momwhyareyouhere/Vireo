#include "talon/text/Encoding.h"

#include <array>

namespace talon::text {

namespace {

constexpr uint32_t kReplacementCharacter = 0xFFFD;

char toLower(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c; }
bool isWhitespace(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\f' || c == '\r'; }

std::string lowercase(std::string_view s)
{
    std::string out(s);
    for (char& c : out)
        c = toLower(c);
    return out;
}

// Code points for bytes 0x80-0x9F in windows-1252 (the rest match Latin-1).
constexpr std::array<uint16_t, 32> kWindows1252High {
    0x20AC, 0x0081, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
    0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008D, 0x017D, 0x008F,
    0x0090, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
    0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x009D, 0x017E, 0x0178,
};

// Walks UTF-8 and either validates it or repairs it. Each maximal invalid
// subsequence becomes one U+FFFD, as the Encoding Standard requires.
bool processUtf8(std::string_view in, std::string* out)
{
    bool valid = true;
    size_t i = 0;
    const size_t n = in.size();
    while (i < n) {
        auto c = static_cast<unsigned char>(in[i]);
        if (c < 0x80) {
            if (out)
                *out += static_cast<char>(c);
            ++i;
            continue;
        }

        size_t length = 0;
        unsigned char low = 0x80;
        unsigned char high = 0xBF;
        if (c >= 0xC2 && c <= 0xDF) {
            length = 2;
        } else if (c >= 0xE0 && c <= 0xEF) {
            length = 3;
            if (c == 0xE0) low = 0xA0;  // no overlong forms
            if (c == 0xED) high = 0x9F; // no surrogates
        } else if (c >= 0xF0 && c <= 0xF4) {
            length = 4;
            if (c == 0xF0) low = 0x90;  // no overlong forms
            if (c == 0xF4) high = 0x8F; // nothing above U+10FFFF
        }

        size_t consumed = 1;
        bool ok = length != 0;
        for (; ok && consumed < length; ++consumed) {
            if (i + consumed >= n) {
                ok = false;
                break;
            }
            auto next = static_cast<unsigned char>(in[i + consumed]);
            unsigned char lo = consumed == 1 ? low : 0x80;
            unsigned char hi = consumed == 1 ? high : 0xBF;
            if (next < lo || next > hi) {
                ok = false;
                break;
            }
        }

        if (!ok) {
            valid = false;
            if (!out)
                return false;
            appendUtf8(*out, kReplacementCharacter);
            i += consumed;
            continue;
        }
        if (out)
            out->append(in.substr(i, length));
        i += length;
    }
    return valid;
}

// Looks for <meta charset=...> or <meta http-equiv content="...; charset=...">
// in the first 1024 bytes, like browsers' prescan.
std::string sniffMetaCharset(std::string_view bytes)
{
    std::string head = lowercase(bytes.substr(0, 1024));
    for (size_t pos = head.find("charset"); pos != std::string::npos; pos = head.find("charset", pos + 7)) {
        size_t metaStart = head.rfind("<meta", pos);
        if (metaStart == std::string::npos || head.find('>', metaStart) < pos)
            continue;

        size_t i = pos + 7;
        while (i < head.size() && isWhitespace(head[i]))
            ++i;
        if (i >= head.size() || head[i] != '=')
            continue;
        ++i;
        while (i < head.size() && isWhitespace(head[i]))
            ++i;
        if (i < head.size() && (head[i] == '"' || head[i] == '\''))
            ++i;

        size_t start = i;
        while (i < head.size() && !isWhitespace(head[i]) && head[i] != '"' && head[i] != '\''
               && head[i] != ';' && head[i] != '>' && head[i] != '/')
            ++i;
        if (i > start)
            return head.substr(start, i - start);
    }
    return {};
}

} // namespace

void appendUtf8(std::string& out, uint32_t cp)
{
    if (cp < 0x80) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

std::string normalizeEncodingLabel(std::string_view label)
{
    size_t start = 0;
    size_t end = label.size();
    while (start < end && isWhitespace(label[start]))
        ++start;
    while (end > start && isWhitespace(label[end - 1]))
        --end;
    std::string name = lowercase(label.substr(start, end - start));

    if (name == "utf-8" || name == "utf8" || name == "unicode-1-1-utf-8")
        return "utf-8";
    // Per the Encoding Standard, all of these labels mean windows-1252.
    for (std::string_view alias : { "windows-1252", "cp1252", "x-cp1252", "iso-8859-1", "iso8859-1",
                                    "iso_8859-1", "iso-ir-100", "latin1", "l1", "us-ascii", "ascii",
                                    "cp819", "ibm819", "csisolatin1" }) {
        if (name == alias)
            return "windows-1252";
    }
    return {};
}

std::string detectHtmlEncoding(std::string_view bytes, std::string_view httpCharset)
{
    if (bytes.starts_with("\xEF\xBB\xBF"))
        return "utf-8";
    if (auto fromHttp = normalizeEncodingLabel(httpCharset); !fromHttp.empty())
        return fromHttp;
    if (auto fromMeta = normalizeEncodingLabel(sniffMetaCharset(bytes)); !fromMeta.empty())
        return fromMeta;
    return isValidUtf8(bytes) ? "utf-8" : "windows-1252";
}

std::string decodeToUtf8(std::string_view bytes, std::string_view encoding)
{
    std::string out;
    out.reserve(bytes.size());

    if (encoding == "windows-1252") {
        for (char ch : bytes) {
            auto c = static_cast<unsigned char>(ch);
            if (c < 0x80)
                out += ch;
            else if (c < 0xA0)
                appendUtf8(out, kWindows1252High[c - 0x80]);
            else
                appendUtf8(out, c);
        }
        return out;
    }

    if (bytes.starts_with("\xEF\xBB\xBF"))
        bytes.remove_prefix(3);
    processUtf8(bytes, &out);
    return out;
}

bool isValidUtf8(std::string_view bytes) { return processUtf8(bytes, nullptr); }

} // namespace talon::text
