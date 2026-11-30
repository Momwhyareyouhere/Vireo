#include "talon/html/Tokenizer.h"

#include <cstdint>
#include <unordered_map>

namespace talon::html {

namespace {

bool isWhitespace(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\f' || c == '\r'; }
bool isAlpha(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
bool isDigit(char c) { return c >= '0' && c <= '9'; }
bool isAlnum(char c) { return isAlpha(c) || isDigit(c); }
char toLower(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c; }

Token characterToken(std::string text)
{
    Token token;
    token.type = Token::Type::Character;
    token.data = std::move(text);
    return token;
}

Token endOfFileToken() { return Token {}; }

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

// A small subset of the ~2200 named references in the spec: the ones that
// show up on real pages. The full table can be generated later.
const std::unordered_map<std::string_view, uint32_t>& namedEntities()
{
    static const std::unordered_map<std::string_view, uint32_t> table {
        { "amp", '&' }, { "lt", '<' }, { "gt", '>' }, { "quot", '"' }, { "apos", '\'' },
        { "nbsp", 0xA0 }, { "copy", 0xA9 }, { "reg", 0xAE }, { "trade", 0x2122 },
        { "hellip", 0x2026 }, { "mdash", 0x2014 }, { "ndash", 0x2013 },
        { "lsquo", 0x2018 }, { "rsquo", 0x2019 }, { "ldquo", 0x201C }, { "rdquo", 0x201D },
        { "laquo", 0xAB }, { "raquo", 0xBB }, { "middot", 0xB7 }, { "bull", 0x2022 },
        { "times", 0xD7 }, { "divide", 0xF7 }, { "deg", 0xB0 }, { "euro", 0x20AC },
        { "pound", 0xA3 }, { "yen", 0xA5 }, { "cent", 0xA2 }, { "sect", 0xA7 },
        { "para", 0xB6 }, { "shy", 0xAD }, { "larr", 0x2190 }, { "rarr", 0x2192 },
        { "uarr", 0x2191 }, { "darr", 0x2193 }, { "hearts", 0x2665 }, { "check", 0x2713 },
    };
    return table;
}

// Old references that browsers accept without a trailing semicolon.
bool isLegacyEntity(std::string_view name)
{
    return name == "amp" || name == "lt" || name == "gt" || name == "quot" || name == "nbsp"
        || name == "copy" || name == "reg";
}

// Decodes the character reference at text[pos] == '&'. On success, appends the
// result to `out`, moves `pos` past the reference and returns true.
bool consumeCharacterReference(std::string_view text, size_t& pos, std::string& out, bool inAttribute)
{
    size_t p = pos + 1;

    if (p < text.size() && text[p] == '#') {
        ++p;
        bool hex = false;
        if (p < text.size() && (text[p] == 'x' || text[p] == 'X')) {
            hex = true;
            ++p;
        }
        size_t digitsStart = p;
        uint32_t cp = 0;
        bool overflow = false;
        while (p < text.size()) {
            char c = text[p];
            uint32_t digit;
            if (isDigit(c))
                digit = static_cast<uint32_t>(c - '0');
            else if (hex && c >= 'a' && c <= 'f')
                digit = static_cast<uint32_t>(c - 'a' + 10);
            else if (hex && c >= 'A' && c <= 'F')
                digit = static_cast<uint32_t>(c - 'A' + 10);
            else
                break;
            if (!overflow) {
                cp = cp * (hex ? 16 : 10) + digit;
                overflow = cp > 0x10FFFF;
            }
            ++p;
        }
        if (p == digitsStart)
            return false;
        if (p < text.size() && text[p] == ';')
            ++p;
        if (overflow || cp == 0 || (cp >= 0xD800 && cp <= 0xDFFF))
            cp = 0xFFFD;
        appendUtf8(out, cp);
        pos = p;
        return true;
    }

    size_t nameStart = p;
    while (p < text.size() && isAlnum(text[p]) && p - nameStart < 32)
        ++p;
    if (p == nameStart)
        return false;

    std::string_view name = text.substr(nameStart, p - nameStart);
    bool hasSemicolon = p < text.size() && text[p] == ';';
    if (!hasSemicolon) {
        if (!isLegacyEntity(name))
            return false;
        // In attributes, "&amp=" stays literal so URLs like ?a=1&copy=2 survive.
        if (inAttribute && p < text.size() && text[p] == '=')
            return false;
    }

    auto it = namedEntities().find(name);
    if (it == namedEntities().end())
        return false;

    appendUtf8(out, it->second);
    pos = hasSemicolon ? p + 1 : p;
    return true;
}

bool isRawTextElement(std::string_view name)
{
    return name == "script" || name == "style" || name == "xmp" || name == "iframe"
        || name == "noembed" || name == "noframes";
}

bool isEscapableRawTextElement(std::string_view name) { return name == "title" || name == "textarea"; }

} // namespace

std::string decodeCharacterReferences(std::string_view text, bool inAttribute)
{
    std::string out;
    out.reserve(text.size());
    size_t pos = 0;
    while (pos < text.size()) {
        size_t amp = text.find('&', pos);
        if (amp == std::string_view::npos) {
            out.append(text.substr(pos));
            break;
        }
        out.append(text.substr(pos, amp - pos));
        pos = amp;
        if (!consumeCharacterReference(text, pos, out, inAttribute)) {
            out += '&';
            ++pos;
        }
    }
    return out;
}

bool Tokenizer::startsWith(std::string_view prefix) const
{
    return m_input.substr(m_pos, prefix.size()) == prefix;
}

bool Tokenizer::startsWithIgnoringCase(std::string_view prefix) const
{
    if (m_input.size() - m_pos < prefix.size())
        return false;
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (toLower(m_input[m_pos + i]) != prefix[i])
            return false;
    }
    return true;
}

Token Tokenizer::next()
{
    if (!m_rawTextEndTag.empty())
        return consumeRawText();

    if (atEnd())
        return endOfFileToken();

    if (peek() != '<')
        return consumeText();

    char c1 = peek(1);
    if (c1 == '!') {
        if (startsWith("<!--"))
            return consumeComment();
        if (startsWithIgnoringCase("<!doctype"))
            return consumeDoctype();
        return consumeBogusComment(2);
    }
    if (c1 == '?')
        return consumeBogusComment(1);
    if (c1 == '/') {
        char c2 = peek(2);
        if (isAlpha(c2))
            return consumeTag(true);
        if (c2 == '>') { // "</>" is dropped entirely
            m_pos += 3;
            return next();
        }
        return consumeBogusComment(2);
    }
    if (isAlpha(c1))
        return consumeTag(false);

    // A lone '<' that doesn't start markup is just text.
    ++m_pos;
    return characterToken("<");
}

Token Tokenizer::consumeText()
{
    size_t end = m_input.find('<', m_pos);
    if (end == std::string_view::npos)
        end = m_input.size();
    std::string_view raw = m_input.substr(m_pos, end - m_pos);
    m_pos = end;
    return characterToken(decodeCharacterReferences(raw));
}

Token Tokenizer::consumeTag(bool isEndTag)
{
    Token token;
    token.type = isEndTag ? Token::Type::EndTag : Token::Type::StartTag;
    m_pos += isEndTag ? 2 : 1;

    while (!atEnd() && !isWhitespace(peek()) && peek() != '/' && peek() != '>')
        token.name += toLower(m_input[m_pos++]);

    for (;;) {
        while (!atEnd() && isWhitespace(peek()))
            ++m_pos;
        if (atEnd())
            return endOfFileToken(); // unterminated tag: the spec drops it

        char c = peek();
        if (c == '>') {
            ++m_pos;
            break;
        }
        if (c == '/') {
            ++m_pos;
            if (peek() == '>') {
                token.selfClosing = true;
                ++m_pos;
                break;
            }
            continue;
        }

        // Attribute name. A leading '=' is part of the name, per spec.
        std::string name;
        name += toLower(m_input[m_pos++]);
        while (!atEnd() && !isWhitespace(peek()) && peek() != '/' && peek() != '>' && peek() != '=')
            name += toLower(m_input[m_pos++]);

        while (!atEnd() && isWhitespace(peek()))
            ++m_pos;

        std::string value;
        if (peek() == '=') {
            ++m_pos;
            while (!atEnd() && isWhitespace(peek()))
                ++m_pos;
            char quote = peek();
            if (quote == '"' || quote == '\'') {
                ++m_pos;
                size_t end = m_input.find(quote, m_pos);
                if (end == std::string_view::npos)
                    return endOfFileToken();
                value = decodeCharacterReferences(m_input.substr(m_pos, end - m_pos), true);
                m_pos = end + 1;
            } else {
                size_t start = m_pos;
                while (!atEnd() && !isWhitespace(peek()) && peek() != '>')
                    ++m_pos;
                value = decodeCharacterReferences(m_input.substr(start, m_pos - start), true);
            }
        }

        // The first occurrence of an attribute wins.
        bool duplicate = false;
        for (const auto& existing : token.attributes)
            duplicate = duplicate || existing.name == name;
        if (!duplicate && !isEndTag)
            token.attributes.push_back({ std::move(name), std::move(value) });
    }

    if (!isEndTag) {
        if (isRawTextElement(token.name)) {
            m_rawTextEndTag = token.name;
            m_rawTextDecodesEntities = false;
        } else if (isEscapableRawTextElement(token.name)) {
            m_rawTextEndTag = token.name;
            m_rawTextDecodesEntities = true;
        }
    }
    return token;
}

Token Tokenizer::consumeComment()
{
    m_pos += 4; // "<!--"
    Token token;
    token.type = Token::Type::Comment;

    // "<!-->" and "<!--->" are empty comments.
    if (peek() == '>') {
        ++m_pos;
        return token;
    }
    if (peek() == '-' && peek(1) == '>') {
        m_pos += 2;
        return token;
    }

    size_t end = m_input.find("-->", m_pos);
    if (end == std::string_view::npos) {
        token.data = std::string(m_input.substr(m_pos));
        m_pos = m_input.size();
    } else {
        token.data = std::string(m_input.substr(m_pos, end - m_pos));
        m_pos = end + 3;
    }
    return token;
}

Token Tokenizer::consumeBogusComment(size_t skip)
{
    m_pos += skip;
    Token token;
    token.type = Token::Type::Comment;
    size_t end = m_input.find('>', m_pos);
    if (end == std::string_view::npos)
        end = m_input.size();
    token.data = std::string(m_input.substr(m_pos, end - m_pos));
    m_pos = end < m_input.size() ? end + 1 : end;
    return token;
}

Token Tokenizer::consumeDoctype()
{
    m_pos += 9; // "<!doctype"
    Token token;
    token.type = Token::Type::Doctype;
    while (!atEnd() && isWhitespace(peek()))
        ++m_pos;
    while (!atEnd() && !isWhitespace(peek()) && peek() != '>')
        token.name += toLower(m_input[m_pos++]);

    size_t end = m_input.find('>', m_pos);
    m_pos = end == std::string_view::npos ? m_input.size() : end + 1;
    return token;
}

Token Tokenizer::consumeRawText()
{
    // Find "</name" followed by whitespace, '/', '>' or the end of input.
    const std::string& name = m_rawTextEndTag;
    size_t end = m_input.size();
    for (size_t i = m_input.find("</", m_pos); i != std::string_view::npos; i = m_input.find("</", i + 2)) {
        if (m_input.size() - (i + 2) < name.size())
            break;
        bool matches = true;
        for (size_t j = 0; j < name.size() && matches; ++j)
            matches = toLower(m_input[i + 2 + j]) == name[j];
        if (!matches)
            continue;
        size_t after = i + 2 + name.size();
        if (after == m_input.size() || isWhitespace(m_input[after]) || m_input[after] == '/' || m_input[after] == '>') {
            end = i;
            break;
        }
    }

    std::string_view raw = m_input.substr(m_pos, end - m_pos);
    m_pos = end;
    m_rawTextEndTag.clear();

    if (raw.empty())
        return next();
    return characterToken(m_rawTextDecodesEntities ? decodeCharacterReferences(raw) : std::string(raw));
}

} // namespace talon::html
