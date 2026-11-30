#pragma once

#include <string>
#include <string_view>

#include "talon/html/Token.h"

namespace talon::html {

// Turns HTML source text into a stream of tokens. Consecutive text is
// returned as one Character token (not one token per character) to keep
// the parser fast.
//
// The input must outlive the tokenizer.
class Tokenizer {
public:
    explicit Tokenizer(std::string_view input) : m_input(input) {}

    Token next();

private:
    bool atEnd() const { return m_pos >= m_input.size(); }
    char peek(size_t offset = 0) const
    {
        return m_pos + offset < m_input.size() ? m_input[m_pos + offset] : '\0';
    }
    bool startsWith(std::string_view prefix) const;
    bool startsWithIgnoringCase(std::string_view prefix) const;

    Token consumeText();
    Token consumeTag(bool isEndTag);
    Token consumeComment();
    Token consumeBogusComment(size_t skip);
    Token consumeDoctype();
    Token consumeRawText();

    std::string_view m_input;
    size_t m_pos = 0;

    // Set after <script>, <style>, <title>, <textarea>, ...: everything up to
    // the matching end tag is text, not markup.
    std::string m_rawTextEndTag;
    bool m_rawTextDecodesEntities = false;
};

// Replaces character references (&amp; &#65; &#x41; ...) with their UTF-8 text.
std::string decodeCharacterReferences(std::string_view text, bool inAttribute = false);

} // namespace talon::html
