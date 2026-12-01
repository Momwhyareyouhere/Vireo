#include "talon/js/Parser.h"

#include <charconv>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace talon::js {

namespace {

// ---------------------------------------------------------------------------
// Lexer: the whole source becomes a vector of tokens up front, which makes
// lookahead (is this "(" the start of an arrow function?) trivial.
// ---------------------------------------------------------------------------

enum class TokenType { Identifier, Number, String, Template, Regex, Punctuator, End };

struct Token {
    TokenType type = TokenType::End;
    std::string value; // identifier name, cooked string, punctuator, regex "/pattern/flags"
    double number = 0;
    bool newlineBefore = false;
    int line = 1;
    // Templates: cooked text parts and the source of each ${...}
    std::vector<std::string> parts;
    std::vector<std::string> substitutions;
    std::vector<int> substitutionLines;
};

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

bool isIdentStart(unsigned char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$' || c >= 0x80; }
bool isIdentPart(unsigned char c) { return isIdentStart(c) || (c >= '0' && c <= '9'); }

int hexValue(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

// Keywords after which a "/" starts a regex rather than a division.
const std::unordered_set<std::string> kRegexAfterKeyword = {
    "return", "typeof", "case", "in", "of", "instanceof", "new", "delete", "void", "throw", "else", "do", "yield", "await",
};

class Lexer {
public:
    Lexer(std::string_view source, int firstLine) : m_src(source), m_line(firstLine) {}

    std::vector<Token> run()
    {
        std::vector<Token> tokens;
        for (;;) {
            bool newline = skipSpaceAndComments();
            Token t;
            t.newlineBefore = newline || tokens.empty();
            t.line = m_line;
            if (m_pos >= m_src.size()) {
                t.type = TokenType::End;
                tokens.push_back(std::move(t));
                return tokens;
            }
            lexToken(t, tokens.empty() ? nullptr : &tokens.back());
            tokens.push_back(std::move(t));
        }
    }

private:
    [[noreturn]] void fail(const std::string& message) { throw SyntaxError { message, m_line }; }

    char peek(size_t ahead = 0) const { return m_pos + ahead < m_src.size() ? m_src[m_pos + ahead] : '\0'; }

    // Returns true if a line break was skipped.
    bool skipSpaceAndComments()
    {
        bool newline = false;
        while (m_pos < m_src.size()) {
            char c = m_src[m_pos];
            if (c == '\n') {
                newline = true;
                ++m_line;
                ++m_pos;
            } else if (c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v') {
                ++m_pos;
            } else if (static_cast<unsigned char>(c) == 0xC2 && peek(1) == '\xA0') { // no-break space
                m_pos += 2;
            } else if (static_cast<unsigned char>(c) == 0xE2 && peek(1) == '\x80' && (peek(2) == '\xA8' || peek(2) == '\xA9')) {
                newline = true; // line/paragraph separator
                m_pos += 3;
            } else if (static_cast<unsigned char>(c) == 0xEF && peek(1) == '\xBB' && peek(2) == '\xBF') { // BOM
                m_pos += 3;
            } else if (c == '/' && peek(1) == '/') {
                while (m_pos < m_src.size() && m_src[m_pos] != '\n')
                    ++m_pos;
            } else if (c == '/' && peek(1) == '*') {
                size_t end = m_src.find("*/", m_pos + 2);
                if (end == std::string_view::npos)
                    fail("unterminated comment");
                for (size_t i = m_pos; i < end; ++i)
                    if (m_src[i] == '\n') {
                        ++m_line;
                        newline = true;
                    }
                m_pos = end + 2;
            } else if (c == '<' && m_src.substr(m_pos, 4) == "<!--") { // old HTML comment hiding
                while (m_pos < m_src.size() && m_src[m_pos] != '\n')
                    ++m_pos;
            } else if (c == '-' && (newline || m_pos == 0) && m_src.substr(m_pos, 3) == "-->") {
                while (m_pos < m_src.size() && m_src[m_pos] != '\n')
                    ++m_pos;
            } else {
                break;
            }
        }
        return newline;
    }

    static bool regexAllowedAfter(const Token* previous)
    {
        if (!previous)
            return true;
        switch (previous->type) {
        case TokenType::Number:
        case TokenType::String:
        case TokenType::Template:
        case TokenType::Regex:
            return false;
        case TokenType::Identifier:
            return kRegexAfterKeyword.contains(previous->value);
        case TokenType::Punctuator:
            return previous->value != ")" && previous->value != "]" && previous->value != "}" && previous->value != "++" && previous->value != "--";
        case TokenType::End:
            return true;
        }
        return true;
    }

    void lexToken(Token& t, const Token* previous)
    {
        unsigned char c = static_cast<unsigned char>(m_src[m_pos]);
        if (isIdentStart(c) || c == '\\' || (c == '#' && isIdentStart(static_cast<unsigned char>(peek(1))))) {
            t.type = TokenType::Identifier;
            size_t start = m_pos;
            ++m_pos;
            while (m_pos < m_src.size() && isIdentPart(static_cast<unsigned char>(m_src[m_pos])))
                ++m_pos;
            t.value = std::string(m_src.substr(start, m_pos - start));
            if (t.value.find('\\') != std::string::npos)
                t.value = unescapeIdentifier(t.value);
            return;
        }
        if ((c >= '0' && c <= '9') || (c == '.' && peek(1) >= '0' && peek(1) <= '9')) {
            lexNumber(t);
            return;
        }
        if (c == '"' || c == '\'') {
            lexString(t, static_cast<char>(c));
            return;
        }
        if (c == '`') {
            lexTemplate(t);
            return;
        }
        if (c == '/' && regexAllowedAfter(previous)) {
            lexRegex(t);
            return;
        }
        static const char* punctuators[] = {
            ">>>=", "...", "===", "!==", "**=", "<<=", ">>=", ">>>", "&&=", "||=", "?\?=", "=>", "==", "!=", "<=", ">=", "&&", "||", "??",
            "?.", "++", "--", "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", "<<", ">>", "**",
        };
        for (const char* p : punctuators) {
            size_t n = std::strlen(p);
            if (m_src.substr(m_pos, n) == p) {
                if (std::string_view(p) == "?." && peek(2) >= '0' && peek(2) <= '9')
                    continue; // a ? .5 : x
                t.type = TokenType::Punctuator;
                t.value = p;
                m_pos += n;
                return;
            }
        }
        if (std::strchr("{}()[];,<>+-*/%&|^!~?:=.@#", static_cast<char>(c))) {
            t.type = TokenType::Punctuator;
            t.value = std::string(1, static_cast<char>(c));
            ++m_pos;
            return;
        }
        fail("unexpected character '" + std::string(1, static_cast<char>(c)) + "'");
    }

    std::string unescapeIdentifier(const std::string& raw)
    {
        std::string out;
        for (size_t i = 0; i < raw.size(); ++i) {
            if (raw[i] == '\\' && i + 1 < raw.size() && raw[i + 1] == 'u') {
                size_t j = i + 2;
                uint32_t cp = 0;
                if (j < raw.size() && raw[j] == '{') {
                    ++j;
                    while (j < raw.size() && raw[j] != '}')
                        cp = cp * 16 + static_cast<uint32_t>(std::max(0, hexValue(raw[j++])));
                    i = j;
                } else {
                    for (int k = 0; k < 4 && j < raw.size(); ++k)
                        cp = cp * 16 + static_cast<uint32_t>(std::max(0, hexValue(raw[j++])));
                    i = j - 1;
                }
                appendUtf8(out, cp);
            } else {
                out += raw[i];
            }
        }
        return out;
    }

    void lexNumber(Token& t)
    {
        t.type = TokenType::Number;
        size_t start = m_pos;
        auto digits = [&](auto valid) {
            std::string out;
            while (m_pos < m_src.size() && (valid(m_src[m_pos]) || m_src[m_pos] == '_')) {
                if (m_src[m_pos] != '_')
                    out += m_src[m_pos];
                ++m_pos;
            }
            return out;
        };
        if (peek() == '0' && (peek(1) == 'x' || peek(1) == 'X' || peek(1) == 'o' || peek(1) == 'O' || peek(1) == 'b' || peek(1) == 'B')) {
            char kind = static_cast<char>(peek(1) | 0x20);
            m_pos += 2;
            int base = kind == 'x' ? 16 : kind == 'o' ? 8 : 2;
            std::string text = digits([&](char ch) { int v = hexValue(ch); return v >= 0 && v < base; });
            double value = 0;
            for (char ch : text)
                value = value * base + hexValue(ch);
            t.number = value;
        } else {
            std::string text = digits([](char ch) { return ch >= '0' && ch <= '9'; });
            // Legacy octal: 0777
            if (text.size() > 1 && text[0] == '0' && text.find_first_of("89") == std::string::npos && peek() != '.') {
                double value = 0;
                for (char ch : text)
                    value = value * 8 + (ch - '0');
                t.number = value;
                if (peek() == 'n')
                    ++m_pos;
                return;
            }
            if (peek() == '.') {
                ++m_pos;
                text += '.';
                text += digits([](char ch) { return ch >= '0' && ch <= '9'; });
            }
            if (peek() == 'e' || peek() == 'E') {
                size_t save = m_pos;
                ++m_pos;
                std::string exponent = "e";
                if (peek() == '+' || peek() == '-')
                    exponent += m_src[m_pos++];
                std::string expDigits = digits([](char ch) { return ch >= '0' && ch <= '9'; });
                if (expDigits.empty())
                    m_pos = save;
                else
                    text += exponent + expDigits;
            }
            if (text.front() == '.')
                text.insert(text.begin(), '0');
            double value = 0;
            std::from_chars(text.data(), text.data() + text.size(), value);
            t.number = value;
        }
        if (peek() == 'n') // BigInt: treated as a number
            ++m_pos;
        if (m_pos < m_src.size() && isIdentStart(static_cast<unsigned char>(m_src[m_pos])))
            fail("bad number " + std::string(m_src.substr(start, m_pos - start + 1)));
    }

    // Reads one escape after a backslash (m_pos at the character after it).
    void readEscape(std::string& out)
    {
        char e = m_src[m_pos++];
        switch (e) {
        case 'n': out += '\n'; break;
        case 't': out += '\t'; break;
        case 'r': out += '\r'; break;
        case 'b': out += '\b'; break;
        case 'f': out += '\f'; break;
        case 'v': out += '\v'; break;
        case '0':
            if (peek() >= '0' && peek() <= '7') { // legacy octal
                int v = 0;
                --m_pos;
                for (int k = 0; k < 3 && peek() >= '0' && peek() <= '7'; ++k)
                    v = v * 8 + (m_src[m_pos++] - '0');
                appendUtf8(out, static_cast<uint32_t>(v));
            } else {
                out += '\0';
            }
            break;
        case 'x': {
            int h1 = hexValue(peek()), h2 = hexValue(peek(1));
            if (h1 < 0 || h2 < 0)
                fail("bad \\x escape");
            m_pos += 2;
            appendUtf8(out, static_cast<uint32_t>(h1 * 16 + h2));
            break;
        }
        case 'u': {
            uint32_t cp = readUnicodeEscape();
            // A surrogate pair written as two escapes: one code point.
            if (cp >= 0xD800 && cp <= 0xDBFF && peek() == '\\' && peek(1) == 'u') {
                size_t save = m_pos;
                m_pos += 2;
                uint32_t low = readUnicodeEscape();
                if (low >= 0xDC00 && low <= 0xDFFF)
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                else
                    m_pos = save;
            }
            appendUtf8(out, cp);
            break;
        }
        case '\r':
            if (peek() == '\n')
                ++m_pos;
            ++m_line;
            break;
        case '\n':
            ++m_line;
            break; // line continuation
        default:
            if (e >= '1' && e <= '7') {
                int v = e - '0';
                for (int k = 0; k < 2 && peek() >= '0' && peek() <= '7'; ++k)
                    v = v * 8 + (m_src[m_pos++] - '0');
                appendUtf8(out, static_cast<uint32_t>(v));
            } else {
                out += e;
            }
        }
    }

    uint32_t readUnicodeEscape()
    {
        uint32_t cp = 0;
        if (peek() == '{') {
            ++m_pos;
            while (m_pos < m_src.size() && m_src[m_pos] != '}') {
                int v = hexValue(m_src[m_pos++]);
                if (v < 0)
                    fail("bad \\u escape");
                cp = cp * 16 + static_cast<uint32_t>(v);
            }
            ++m_pos;
            return cp;
        }
        for (int k = 0; k < 4; ++k) {
            int v = hexValue(peek());
            if (v < 0)
                fail("bad \\u escape");
            cp = cp * 16 + static_cast<uint32_t>(v);
            ++m_pos;
        }
        return cp;
    }

    void lexString(Token& t, char quote)
    {
        t.type = TokenType::String;
        ++m_pos;
        std::string out;
        for (;;) {
            if (m_pos >= m_src.size() || m_src[m_pos] == '\n')
                fail("unterminated string");
            char c = m_src[m_pos++];
            if (c == quote)
                break;
            if (c == '\\')
                readEscape(out);
            else
                out += c;
        }
        t.value = std::move(out);
    }

    void lexTemplate(Token& t)
    {
        t.type = TokenType::Template;
        ++m_pos;
        std::string part;
        for (;;) {
            if (m_pos >= m_src.size())
                fail("unterminated template");
            char c = m_src[m_pos++];
            if (c == '`')
                break;
            if (c == '\\') {
                readEscape(part);
            } else if (c == '$' && peek() == '{') {
                ++m_pos;
                t.parts.push_back(std::move(part));
                part.clear();
                t.substitutionLines.push_back(m_line);
                size_t start = m_pos;
                skipBalanced();
                t.substitutions.push_back(std::string(m_src.substr(start, m_pos - start - 1)));
            } else {
                if (c == '\n')
                    ++m_line;
                part += c;
            }
        }
        t.parts.push_back(std::move(part));
    }

    // Skips to just past the "}" closing a template substitution.
    void skipBalanced()
    {
        int depth = 1;
        while (m_pos < m_src.size()) {
            char c = m_src[m_pos++];
            if (c == '{') {
                ++depth;
            } else if (c == '}') {
                if (--depth == 0)
                    return;
            } else if (c == '"' || c == '\'') {
                while (m_pos < m_src.size() && m_src[m_pos] != c) {
                    if (m_src[m_pos] == '\\')
                        ++m_pos;
                    ++m_pos;
                }
                ++m_pos;
            } else if (c == '`') {
                while (m_pos < m_src.size() && m_src[m_pos] != '`') {
                    if (m_src[m_pos] == '\\') {
                        ++m_pos;
                    } else if (m_src[m_pos] == '$' && m_pos + 1 < m_src.size() && m_src[m_pos + 1] == '{') {
                        m_pos += 2;
                        skipBalanced();
                        continue;
                    }
                    ++m_pos;
                }
                ++m_pos;
            } else if (c == '\n') {
                ++m_line;
            }
        }
        fail("unterminated template substitution");
    }

    void lexRegex(Token& t)
    {
        t.type = TokenType::Regex;
        size_t start = m_pos;
        ++m_pos;
        bool inClass = false;
        for (;;) {
            if (m_pos >= m_src.size() || m_src[m_pos] == '\n')
                fail("unterminated regular expression");
            char c = m_src[m_pos++];
            if (c == '\\') {
                ++m_pos;
            } else if (c == '[') {
                inClass = true;
            } else if (c == ']') {
                inClass = false;
            } else if (c == '/' && !inClass) {
                break;
            }
        }
        while (m_pos < m_src.size() && isIdentPart(static_cast<unsigned char>(m_src[m_pos])))
            ++m_pos;
        t.value = std::string(m_src.substr(start, m_pos - start));
    }

    std::string_view m_src;
    size_t m_pos = 0;
    int m_line;
};

// ---------------------------------------------------------------------------
// Parser
// ---------------------------------------------------------------------------

const std::unordered_set<std::string> kReserved = {
    "break", "case", "catch", "class", "const", "continue", "debugger", "default", "delete", "do", "else", "export", "extends",
    "finally", "for", "function", "if", "import", "in", "instanceof", "new", "return", "super", "switch", "this", "throw", "try",
    "typeof", "var", "void", "while", "with", "null", "true", "false", "enum",
};

class Parser {
public:
    Parser(Program& program, std::vector<Token> tokens) : m_program(program), m_tokens(std::move(tokens)) {}

    Node* parseProgram()
    {
        Node* program = make(NodeKind::Program);
        m_functions.push_back(program);
        if (directivePrologue())
            program->strict = true;
        while (!atEnd())
            program->list.push_back(parseStatement());
        m_functions.pop_back();
        return program;
    }

    Node* parseExpressionOnly()
    {
        Node* e = parseExpression();
        if (!atEnd())
            fail("unexpected " + describe(cur()));
        return e;
    }

    // Template substitutions are parsed by a nested parser that shares our
    // function context (for `arguments`).
    std::vector<Node*>* functionStack() { return &m_functions; }
    void inheritFunctions(const std::vector<Node*>& f) { m_functions = f; }

private:
    // --- Tokens ---
    const Token& cur() const { return m_tokens[m_pos]; }
    const Token& ahead(size_t n) const { return m_tokens[std::min(m_pos + n, m_tokens.size() - 1)]; }
    bool atEnd() const { return cur().type == TokenType::End; }
    bool is(std::string_view punct) const { return cur().type == TokenType::Punctuator && cur().value == punct; }
    bool isWord(std::string_view word) const { return cur().type == TokenType::Identifier && cur().value == word; }
    bool isAhead(size_t n, std::string_view punct) const { return ahead(n).type == TokenType::Punctuator && ahead(n).value == punct; }
    const Token& advance() { return m_tokens[m_pos < m_tokens.size() - 1 ? m_pos++ : m_pos]; }
    bool eat(std::string_view punct)
    {
        if (!is(punct))
            return false;
        advance();
        return true;
    }
    bool eatWord(std::string_view word)
    {
        if (!isWord(word))
            return false;
        advance();
        return true;
    }
    void expect(std::string_view punct)
    {
        if (!eat(punct))
            fail("expected '" + std::string(punct) + "' but found " + describe(cur()));
    }
    void expectWord(std::string_view word)
    {
        if (!eatWord(word))
            fail("expected '" + std::string(word) + "' but found " + describe(cur()));
    }
    static std::string describe(const Token& t)
    {
        switch (t.type) {
        case TokenType::End: return "end of input";
        case TokenType::String: return "string";
        case TokenType::Number: return "number";
        case TokenType::Template: return "template";
        case TokenType::Regex: return "regular expression";
        default: return "'" + t.value + "'";
        }
    }
    [[noreturn]] void fail(const std::string& message) { throw SyntaxError { message, cur().line }; }

    // Automatic semicolon insertion.
    void consumeSemicolon()
    {
        if (eat(";"))
            return;
        if (is("}") || atEnd() || cur().newlineBefore)
            return;
        fail("expected ';' but found " + describe(cur()));
    }

    Node* make(NodeKind kind)
    {
        Node& n = m_program.nodes.emplace_back();
        n.kind = kind;
        n.line = cur().line;
        return &n;
    }
    Node* make(NodeKind kind, std::string text)
    {
        Node* n = make(kind);
        n->text = std::move(text);
        return n;
    }

    Node* currentFunction() { return m_functions.empty() ? nullptr : m_functions.back(); }

    bool directivePrologue()
    {
        // "use strict"; at the top of a script or function body
        return cur().type == TokenType::String && cur().value == "use strict" && (ahead(1).type != TokenType::Punctuator || ahead(1).value == ";" || ahead(1).newlineBefore);
    }

    bool isIdentifierName() const { return cur().type == TokenType::Identifier; }
    bool isBindingIdentifier() const { return cur().type == TokenType::Identifier && !kReserved.contains(cur().value); }

    std::string identifier()
    {
        if (!isBindingIdentifier())
            fail("expected a name but found " + describe(cur()));
        return advance().value;
    }

    // --- Statements ---

    Node* parseStatement()
    {
        const Token& t = cur();
        if (t.type == TokenType::Punctuator) {
            if (t.value == "{")
                return parseBlock();
            if (t.value == ";") {
                advance();
                return make(NodeKind::Empty);
            }
        }
        if (t.type == TokenType::Identifier) {
            const std::string& w = t.value;
            if (w == "var" || w == "const" || (w == "let" && (ahead(1).type == TokenType::Identifier || isAhead(1, "[") || isAhead(1, "{")))) {
                Node* decl = parseVarDecl(false);
                consumeSemicolon();
                return decl;
            }
            if (w == "function")
                return parseFunction(true, false);
            if (w == "async" && ahead(1).type == TokenType::Identifier && ahead(1).value == "function" && !ahead(1).newlineBefore) {
                advance();
                return parseFunction(true, true);
            }
            if (w == "class")
                return parseClass(true);
            if (w == "if")
                return parseIf();
            if (w == "for")
                return parseFor();
            if (w == "while") {
                Node* n = make(NodeKind::While);
                advance();
                expect("(");
                n->a = parseExpression();
                expect(")");
                n->d = parseStatement();
                return n;
            }
            if (w == "do") {
                Node* n = make(NodeKind::DoWhile);
                advance();
                n->d = parseStatement();
                expectWord("while");
                expect("(");
                n->a = parseExpression();
                expect(")");
                eat(";");
                return n;
            }
            if (w == "return") {
                Node* n = make(NodeKind::Return);
                advance();
                if (!is(";") && !is("}") && !atEnd() && !cur().newlineBefore)
                    n->a = parseExpression();
                consumeSemicolon();
                return n;
            }
            if (w == "break" || w == "continue") {
                Node* n = make(w == "break" ? NodeKind::Break : NodeKind::Continue);
                advance();
                if (cur().type == TokenType::Identifier && !cur().newlineBefore && !kReserved.contains(cur().value))
                    n->text = advance().value;
                consumeSemicolon();
                return n;
            }
            if (w == "throw") {
                Node* n = make(NodeKind::Throw);
                advance();
                if (cur().newlineBefore)
                    fail("line break after throw");
                n->a = parseExpression();
                consumeSemicolon();
                return n;
            }
            if (w == "try")
                return parseTry();
            if (w == "switch")
                return parseSwitch();
            if (w == "debugger") {
                advance();
                consumeSemicolon();
                return make(NodeKind::Debugger);
            }
            if (w == "import" && !isAhead(1, "(") && !isAhead(1, "."))
                fail("import statements need a module script");
            if (w == "export")
                fail("export statements need a module script");
            if (w == "with")
                fail("'with' is not supported");
            if (!kReserved.contains(w) && isAhead(1, ":")) {
                Node* n = make(NodeKind::Labeled, advance().value);
                advance();
                n->a = parseStatement();
                return n;
            }
        }
        Node* n = make(NodeKind::ExprStmt);
        n->a = parseExpression();
        consumeSemicolon();
        return n;
    }

    Node* parseBlock()
    {
        Node* block = make(NodeKind::Block);
        expect("{");
        while (!is("}")) {
            if (atEnd())
                fail("missing '}'");
            block->list.push_back(parseStatement());
        }
        advance();
        return block;
    }

    Node* parseVarDecl(bool inFor)
    {
        Node* decl = make(NodeKind::VarDecl, advance().value); // var / let / const
        do {
            Node* d = make(NodeKind::Declarator);
            d->a = parseBindingTarget();
            if (eat("="))
                d->b = parseAssignment(inFor);
            decl->list.push_back(d);
        } while (eat(","));
        return decl;
    }

    Node* parseIf()
    {
        Node* n = make(NodeKind::If);
        advance();
        expect("(");
        n->a = parseExpression();
        expect(")");
        n->b = parseStatement();
        if (eatWord("else"))
            n->c = parseStatement();
        return n;
    }

    Node* parseFor()
    {
        Node* forNode = make(NodeKind::For);
        advance();
        bool isAwait = eatWord("await");
        expect("(");
        Node* init = nullptr;
        if (!is(";")) {
            if (isWord("var") || isWord("const") || (isWord("let") && (ahead(1).type == TokenType::Identifier || isAhead(1, "[") || isAhead(1, "{"))))
                init = parseVarDecl(true);
            else
                init = parseExpression(true);
        }
        if (isWord("of") || isWord("in")) {
            bool of = advance().value == "of";
            Node* n = make(of ? NodeKind::ForOf : NodeKind::ForIn);
            n->flag2 = isAwait;
            n->a = init->kind == NodeKind::VarDecl ? init : toPattern(init);
            n->b = of ? parseAssignment() : parseExpression();
            expect(")");
            n->d = parseStatement();
            return n;
        }
        forNode->a = init;
        expect(";");
        if (!is(";"))
            forNode->b = parseExpression();
        expect(";");
        if (!is(")"))
            forNode->c = parseExpression();
        expect(")");
        forNode->d = parseStatement();
        return forNode;
    }

    Node* parseTry()
    {
        Node* n = make(NodeKind::Try);
        advance();
        n->a = parseBlock();
        if (eatWord("catch")) {
            if (eat("(")) {
                n->b = parseBindingTarget();
                expect(")");
            }
            n->c = parseBlock();
        }
        if (eatWord("finally"))
            n->d = parseBlock();
        if (!n->c && !n->d)
            fail("try without catch or finally");
        return n;
    }

    Node* parseSwitch()
    {
        Node* n = make(NodeKind::Switch);
        advance();
        expect("(");
        n->a = parseExpression();
        expect(")");
        expect("{");
        while (!eat("}")) {
            Node* c = make(NodeKind::Case);
            if (eatWord("default")) {
                c->a = nullptr;
            } else {
                expectWord("case");
                c->a = parseExpression();
            }
            expect(":");
            while (!is("}") && !isWord("case") && !isWord("default")) {
                if (atEnd())
                    fail("missing '}' in switch");
                c->list.push_back(parseStatement());
            }
            n->list.push_back(c);
        }
        return n;
    }

    // --- Functions and classes ---

    // function [*] [name] (params) { body }
    Node* parseFunction(bool declaration, bool isAsync)
    {
        Node* fn = make(declaration ? NodeKind::FunctionDecl : NodeKind::Function);
        expectWord("function");
        fn->flag = eat("*");
        fn->flag2 = isAsync;
        if (isBindingIdentifier() || (cur().type == TokenType::Identifier && (cur().value == "yield" || cur().value == "await")))
            fn->text = advance().value;
        else if (declaration)
            fail("function needs a name");
        parseFunctionRest(fn);
        return fn;
    }

    // (params) { body }, for functions and methods.
    void parseFunctionRest(Node* fn)
    {
        m_functions.push_back(fn);
        expect("(");
        parseParameters(fn->list, ")");
        fn->a = parseFunctionBody(fn);
        m_functions.pop_back();
    }

    void parseParameters(std::vector<Node*>& params, std::string_view close)
    {
        while (!eat(close)) {
            if (eat("...")) {
                Node* rest = make(NodeKind::Rest);
                rest->a = parseBindingTarget();
                params.push_back(rest);
                eat(",");
                continue;
            }
            Node* target = parseBindingTarget();
            if (eat("=")) {
                Node* withDefault = make(NodeKind::AssignPattern);
                withDefault->a = target;
                withDefault->b = parseAssignment();
                target = withDefault;
            }
            params.push_back(target);
            if (!is(close))
                expect(",");
        }
    }

    Node* parseFunctionBody(Node* fn)
    {
        Node* body = make(NodeKind::Block);
        expect("{");
        if (directivePrologue())
            fn->strict = true;
        while (!is("}")) {
            if (atEnd())
                fail("missing '}' at the end of a function");
            body->list.push_back(parseStatement());
        }
        advance();
        return body;
    }

    Node* parseClass(bool declaration)
    {
        Node* cls = make(declaration ? NodeKind::ClassDecl : NodeKind::Class);
        expectWord("class");
        if (isBindingIdentifier())
            cls->text = advance().value;
        else if (declaration)
            fail("class needs a name");
        if (eatWord("extends"))
            cls->a = parseLeftHandSide();
        expect("{");
        while (!eat("}")) {
            if (eat(";"))
                continue;
            Node* member = make(NodeKind::ClassMember, "method");
            if (isWord("static") && !isAhead(1, "(") && !isAhead(1, "=")) {
                advance();
                member->flag = true;
                if (is("{")) { // static initialization block
                    member->text = "static-block";
                    Node* fn = make(NodeKind::Function);
                    fn->strict = true;
                    m_functions.push_back(fn);
                    fn->a = parseFunctionBody(fn);
                    m_functions.pop_back();
                    member->b = fn;
                    cls->list.push_back(member);
                    continue;
                }
            }
            bool isAsync = false, generator = false;
            if (isWord("async") && !isAhead(1, "(") && !isAhead(1, "=") && !ahead(1).newlineBefore) {
                advance();
                isAsync = true;
            }
            if (eat("*"))
                generator = true;
            if ((isWord("get") || isWord("set")) && !isAhead(1, "(") && !isAhead(1, "=") && !isAhead(1, ";") && !isAhead(1, "}")) {
                member->text = advance().value;
            }
            member->a = parsePropertyKey(member->flag2);
            if (is("(")) {
                Node* fn = make(NodeKind::Function);
                fn->flag = generator;
                fn->flag2 = isAsync;
                fn->strict = true;
                parseFunctionRest(fn);
                member->b = fn;
                if (!member->flag && !member->flag2 && member->text == "method" && member->a->text == "constructor")
                    member->text = "constructor";
            } else {
                member->text = "field";
                if (eat("=")) {
                    // Field initializers run like methods (`this` is the instance).
                    Node* fn = make(NodeKind::Function);
                    fn->strict = true;
                    m_functions.push_back(fn);
                    member->b = parseAssignment();
                    m_functions.pop_back();
                    member->c = fn;
                }
                consumeSemicolon();
            }
            cls->list.push_back(member);
        }
        return cls;
    }

    // Identifier, string, number or [computed]. Sets `computed`.
    Node* parsePropertyKey(bool& computed)
    {
        computed = false;
        if (eat("[")) {
            computed = true;
            Node* key = parseAssignment();
            expect("]");
            return key;
        }
        const Token& t = cur();
        if (t.type == TokenType::Identifier || t.type == TokenType::String) {
            Node* key = make(NodeKind::String, advance().value);
            return key;
        }
        if (t.type == TokenType::Number) {
            Node* key = make(NodeKind::Number);
            key->number = advance().number;
            return key;
        }
        fail("expected a property name but found " + describe(t));
    }

    // --- Binding patterns ---

    Node* parseBindingTarget()
    {
        if (is("["))
            return parseArrayPattern();
        if (is("{"))
            return parseObjectPattern();
        if (cur().type == TokenType::Identifier && (cur().value == "yield" || cur().value == "await" || cur().value == "let"))
            return make(NodeKind::Identifier, advance().value);
        return make(NodeKind::Identifier, identifier());
    }

    Node* withDefault(Node* target)
    {
        if (!eat("="))
            return target;
        Node* n = make(NodeKind::AssignPattern);
        n->a = target;
        n->b = parseAssignment();
        return n;
    }

    Node* parseArrayPattern()
    {
        Node* pattern = make(NodeKind::ArrayPattern);
        expect("[");
        while (!eat("]")) {
            if (is(",")) {
                advance();
                pattern->list.push_back(make(NodeKind::Hole));
                continue;
            }
            if (eat("...")) {
                Node* rest = make(NodeKind::Rest);
                rest->a = parseBindingTarget();
                pattern->list.push_back(rest);
            } else {
                pattern->list.push_back(withDefault(parseBindingTarget()));
            }
            if (!is("]"))
                expect(",");
        }
        return pattern;
    }

    Node* parseObjectPattern()
    {
        Node* pattern = make(NodeKind::ObjectPattern);
        expect("{");
        while (!eat("}")) {
            if (eat("...")) {
                Node* rest = make(NodeKind::Rest);
                rest->a = parseBindingTarget();
                pattern->list.push_back(rest);
            } else {
                Node* prop = make(NodeKind::PatternProperty);
                bool shorthandPossible = isIdentifierName() && !isAhead(1, ":");
                std::string name = cur().value;
                prop->a = parsePropertyKey(prop->flag);
                if (eat(":")) {
                    prop->b = withDefault(parseBindingTarget());
                } else {
                    if (!shorthandPossible)
                        fail("expected ':' in pattern");
                    prop->b = withDefault(make(NodeKind::Identifier, name));
                }
                pattern->list.push_back(prop);
            }
            if (!is("}"))
                expect(",");
        }
        return pattern;
    }

    // Converts an expression parsed before we knew it was a pattern
    // ([a, b] = ..., (x, y) => ...) into one.
    Node* toPattern(Node* e)
    {
        switch (e->kind) {
        case NodeKind::Identifier:
        case NodeKind::Member:
        case NodeKind::ArrayPattern:
        case NodeKind::ObjectPattern:
        case NodeKind::AssignPattern:
            return e;
        case NodeKind::Assign:
            if (e->text != "=")
                break;
            e->kind = NodeKind::AssignPattern;
            e->a = toPattern(e->a);
            return e;
        case NodeKind::Array: {
            e->kind = NodeKind::ArrayPattern;
            for (Node*& item : e->list) {
                if (item->kind == NodeKind::Spread) {
                    item->kind = NodeKind::Rest;
                    item->a = toPattern(item->a);
                } else if (item->kind != NodeKind::Hole) {
                    item = toPattern(item);
                }
            }
            return e;
        }
        case NodeKind::Object: {
            e->kind = NodeKind::ObjectPattern;
            for (Node*& prop : e->list) {
                if (prop->text == "spread") {
                    Node* rest = make(NodeKind::Rest);
                    rest->a = toPattern(prop->b);
                    prop = rest;
                    continue;
                }
                if (prop->text != "init")
                    fail("invalid destructuring target");
                prop->kind = NodeKind::PatternProperty;
                prop->b = toPattern(prop->b);
            }
            return e;
        }
        default:
            break;
        }
        fail("invalid assignment target");
    }

    // --- Expressions ---

    Node* parseExpression(bool noIn = false)
    {
        Node* e = parseAssignment(noIn);
        if (!is(","))
            return e;
        Node* seq = make(NodeKind::Sequence);
        seq->list.push_back(e);
        while (eat(","))
            seq->list.push_back(parseAssignment(noIn));
        return seq;
    }

    // Index of the token matching the "(" at `index`, or 0.
    size_t matchingParen(size_t index) const
    {
        int depth = 0;
        for (size_t i = index; i < m_tokens.size(); ++i) {
            const Token& t = m_tokens[i];
            if (t.type != TokenType::Punctuator)
                continue;
            if (t.value == "(" || t.value == "[" || t.value == "{")
                ++depth;
            else if (t.value == ")" || t.value == "]" || t.value == "}") {
                if (--depth == 0)
                    return i;
            }
        }
        return 0;
    }

    bool arrowAhead() const
    {
        // x => ..., async x => ..., (...) => ..., async (...) => ...
        size_t i = m_pos;
        if (m_tokens[i].type == TokenType::Identifier && m_tokens[i].value == "async" && !m_tokens[i + 1].newlineBefore
            && (m_tokens[i + 1].type == TokenType::Identifier || (m_tokens[i + 1].type == TokenType::Punctuator && m_tokens[i + 1].value == "(")))
            ++i;
        if (m_tokens[i].type == TokenType::Identifier && !kReserved.contains(m_tokens[i].value))
            return m_tokens[i + 1].type == TokenType::Punctuator && m_tokens[i + 1].value == "=>" && !m_tokens[i + 1].newlineBefore;
        if (m_tokens[i].type == TokenType::Punctuator && m_tokens[i].value == "(") {
            size_t close = matchingParen(i);
            return close && close + 1 < m_tokens.size() && m_tokens[close + 1].type == TokenType::Punctuator && m_tokens[close + 1].value == "=>";
        }
        return false;
    }

    Node* parseArrow()
    {
        Node* fn = make(NodeKind::Arrow);
        if (isWord("async") && !isAhead(1, "=>")) {
            advance();
            fn->flag2 = true;
        }
        m_functions.push_back(fn); // for `await` in async arrows; `arguments` skips arrows
        if (eat("("))
            parseParameters(fn->list, ")");
        else
            fn->list.push_back(make(NodeKind::Identifier, advance().value));
        expect("=>");
        if (is("{")) {
            Node* body = make(NodeKind::Block);
            advance();
            while (!is("}")) {
                if (atEnd())
                    fail("missing '}' in arrow function");
                body->list.push_back(parseStatement());
            }
            advance();
            fn->a = body;
        } else {
            fn->a = parseAssignment();
            fn->flag = true; // expression body
        }
        m_functions.pop_back();
        return fn;
    }

    Node* parseAssignment(bool noIn = false)
    {
        if (arrowAhead())
            return parseArrow();
        if (isWord("yield") && currentFunction() && currentFunction()->kind != NodeKind::Arrow && currentFunction()->flag) {
            Node* y = make(NodeKind::Yield);
            advance();
            y->flag = eat("*");
            if (!is(")") && !is("]") && !is("}") && !is(",") && !is(";") && !is(":") && !atEnd() && !cur().newlineBefore)
                y->a = parseAssignment(noIn);
            return y;
        }
        Node* left = parseConditional(noIn);
        if (cur().type == TokenType::Punctuator) {
            static const std::unordered_set<std::string> ops = { "=", "+=", "-=", "*=", "/=", "%=", "**=", "<<=", ">>=", ">>>=", "&=", "|=", "^=", "&&=", "||=", "?\?=" };
            if (ops.contains(cur().value)) {
                Node* n = make(NodeKind::Assign, advance().value);
                n->a = n->text == "=" ? toPattern(left) : left;
                if (n->text != "=" && left->kind != NodeKind::Identifier && left->kind != NodeKind::Member)
                    fail("invalid assignment target");
                n->b = parseAssignment(noIn);
                return n;
            }
        }
        return left;
    }

    Node* parseConditional(bool noIn)
    {
        Node* test = parseBinary(0, noIn);
        if (!eat("?"))
            return test;
        Node* n = make(NodeKind::Conditional);
        n->a = test;
        n->b = parseAssignment();
        expect(":");
        n->c = parseAssignment(noIn);
        return n;
    }

    int precedence(const Token& t, bool noIn) const
    {
        if (t.type == TokenType::Identifier) {
            if (t.value == "instanceof" || (t.value == "in" && !noIn))
                return 7;
            return -1;
        }
        if (t.type != TokenType::Punctuator)
            return -1;
        static const std::unordered_map<std::string, int> table = {
            { "??", 1 }, { "||", 1 }, { "&&", 2 }, { "|", 3 }, { "^", 4 }, { "&", 5 }, { "==", 6 }, { "!=", 6 }, { "===", 6 },
            { "!==", 6 }, { "<", 7 }, { ">", 7 }, { "<=", 7 }, { ">=", 7 }, { "<<", 8 }, { ">>", 8 }, { ">>>", 8 }, { "+", 9 },
            { "-", 9 }, { "*", 10 }, { "/", 10 }, { "%", 10 }, { "**", 11 },
        };
        auto it = table.find(t.value);
        return it == table.end() ? -1 : it->second;
    }

    Node* parseBinary(int minPrecedence, bool noIn)
    {
        Node* left = parseUnary();
        for (;;) {
            int p = precedence(cur(), noIn);
            if (p < 0 || p < minPrecedence)
                return left;
            std::string op = advance().value;
            // ** is right-associative.
            Node* right = op == "**" ? parseBinary(p, noIn) : parseBinary(p + 1, noIn);
            bool logical = op == "&&" || op == "||" || op == "??";
            Node* n = make(logical ? NodeKind::Logical : NodeKind::Binary, op);
            n->a = left;
            n->b = right;
            left = n;
        }
    }

    Node* parseUnary()
    {
        const Token& t = cur();
        if (t.type == TokenType::Punctuator && (t.value == "!" || t.value == "-" || t.value == "+" || t.value == "~")) {
            Node* n = make(NodeKind::Unary, advance().value);
            n->a = parseUnary();
            return n;
        }
        if (t.type == TokenType::Punctuator && (t.value == "++" || t.value == "--")) {
            Node* n = make(NodeKind::Update, advance().value);
            n->flag = true; // prefix
            n->a = parseUnary();
            return n;
        }
        if (t.type == TokenType::Identifier && (t.value == "typeof" || t.value == "void" || t.value == "delete")) {
            Node* n = make(NodeKind::Unary, advance().value);
            n->a = parseUnary();
            return n;
        }
        if (t.type == TokenType::Identifier && t.value == "await" && currentFunction() && currentFunction()->flag2) {
            Node* n = make(NodeKind::Await);
            advance();
            n->a = parseUnary();
            return n;
        }
        return parsePostfix();
    }

    Node* parsePostfix()
    {
        Node* e = parseLeftHandSide();
        if ((is("++") || is("--")) && !cur().newlineBefore) {
            Node* n = make(NodeKind::Update, advance().value);
            n->a = e;
            return n;
        }
        return e;
    }

    // Member access, calls, `new`, optional chains and tagged templates.
    Node* parseLeftHandSide()
    {
        Node* e;
        if (isWord("new")) {
            e = parseNew();
        } else {
            e = parsePrimary();
        }
        bool optional = false;
        for (;;) {
            if (is(".")) {
                advance();
                Node* m = make(NodeKind::Member);
                m->a = e;
                if (cur().type != TokenType::Identifier)
                    fail("expected a property name after '.'");
                m->b = make(NodeKind::String, advance().value);
                e = m;
            } else if (is("?.")) {
                advance();
                optional = true;
                if (is("(")) {
                    Node* call = make(NodeKind::Call);
                    call->a = e;
                    call->flag2 = true;
                    advance();
                    parseArguments(call->list);
                    e = call;
                } else if (eat("[")) {
                    Node* m = make(NodeKind::Member);
                    m->a = e;
                    m->b = parseExpression();
                    m->flag = true;
                    m->flag2 = true;
                    expect("]");
                    e = m;
                } else {
                    Node* m = make(NodeKind::Member);
                    m->a = e;
                    m->flag2 = true;
                    if (cur().type != TokenType::Identifier)
                        fail("expected a property name after '?.'");
                    m->b = make(NodeKind::String, advance().value);
                    e = m;
                }
            } else if (is("[")) {
                advance();
                Node* m = make(NodeKind::Member);
                m->a = e;
                m->b = parseExpression();
                m->flag = true;
                expect("]");
                e = m;
            } else if (is("(")) {
                advance();
                Node* call = make(NodeKind::Call);
                call->a = e;
                parseArguments(call->list);
                e = call;
            } else if (cur().type == TokenType::Template) {
                Node* tagged = make(NodeKind::TaggedTemplate);
                tagged->a = e;
                tagged->b = parseTemplate();
                e = tagged;
            } else {
                break;
            }
        }
        if (optional) {
            Node* chain = make(NodeKind::OptionalChain);
            chain->a = e;
            return chain;
        }
        return e;
    }

    Node* parseNew()
    {
        Node* n = make(NodeKind::New);
        advance(); // new
        if (is(".")) { // new.target
            advance();
            expectWord("target");
            return make(NodeKind::NewTarget);
        }
        Node* callee = isWord("new") ? parseNew() : parsePrimary();
        for (;;) {
            if (is(".")) {
                advance();
                Node* m = make(NodeKind::Member);
                m->a = callee;
                m->b = make(NodeKind::String, advance().value);
                callee = m;
            } else if (is("[")) {
                advance();
                Node* m = make(NodeKind::Member);
                m->a = callee;
                m->b = parseExpression();
                m->flag = true;
                expect("]");
                callee = m;
            } else {
                break;
            }
        }
        n->a = callee;
        if (eat("("))
            parseArguments(n->list);
        return n;
    }

    void parseArguments(std::vector<Node*>& args)
    {
        while (!eat(")")) {
            if (eat("...")) {
                Node* s = make(NodeKind::Spread);
                s->a = parseAssignment();
                args.push_back(s);
            } else {
                args.push_back(parseAssignment());
            }
            if (!is(")"))
                expect(",");
        }
    }

    Node* parseTemplate()
    {
        const Token& t = advance();
        Node* n = make(NodeKind::Template);
        for (size_t i = 0; i < t.parts.size(); ++i) {
            n->list.push_back(make(NodeKind::String, t.parts[i]));
            if (i < t.substitutions.size()) {
                Lexer lexer(t.substitutions[i], t.substitutionLines[i]);
                Parser inner(m_program, lexer.run());
                inner.inheritFunctions(m_functions);
                n->list.push_back(inner.parseExpressionOnly());
            }
        }
        return n;
    }

    Node* parsePrimary()
    {
        const Token& t = cur();
        switch (t.type) {
        case TokenType::Number: {
            Node* n = make(NodeKind::Number);
            n->number = advance().number;
            return n;
        }
        case TokenType::String:
            return make(NodeKind::String, advance().value);
        case TokenType::Template:
            return parseTemplate();
        case TokenType::Regex:
            return make(NodeKind::Regex, advance().value);
        case TokenType::End:
            fail("unexpected end of input");
        case TokenType::Punctuator:
            if (t.value == "(") {
                advance();
                Node* e = parseExpression();
                expect(")");
                return e;
            }
            if (t.value == "[")
                return parseArrayLiteral();
            if (t.value == "{")
                return parseObjectLiteral();
            fail("unexpected " + describe(t));
        case TokenType::Identifier:
            break;
        }
        const std::string& w = t.value;
        if (w == "function")
            return parseFunction(false, false);
        if (w == "async" && ahead(1).type == TokenType::Identifier && ahead(1).value == "function" && !ahead(1).newlineBefore) {
            advance();
            return parseFunction(false, true);
        }
        if (w == "class")
            return parseClass(false);
        if (w == "this") {
            advance();
            return make(NodeKind::This);
        }
        if (w == "super") {
            advance();
            return make(NodeKind::Super);
        }
        if (w == "null") {
            advance();
            return make(NodeKind::Null);
        }
        if (w == "true" || w == "false") {
            Node* n = make(NodeKind::Boolean);
            n->flag = advance().value == "true";
            return n;
        }
        if (w == "import") // dynamic import(): not supported, but parse it
            fail("import() needs module support");
        if (kReserved.contains(w))
            fail("unexpected " + describe(t));
        if (w == "arguments") { // arrows use their enclosing function's arguments
            for (auto it = m_functions.rbegin(); it != m_functions.rend(); ++it) {
                if ((*it)->kind != NodeKind::Arrow) {
                    (*it)->usesArguments = true;
                    break;
                }
            }
        }
        return make(NodeKind::Identifier, advance().value);
    }

    Node* parseArrayLiteral()
    {
        Node* n = make(NodeKind::Array);
        expect("[");
        while (!eat("]")) {
            if (is(",")) {
                advance();
                n->list.push_back(make(NodeKind::Hole));
                continue;
            }
            if (eat("...")) {
                Node* s = make(NodeKind::Spread);
                s->a = parseAssignment();
                n->list.push_back(s);
            } else {
                n->list.push_back(parseAssignment());
            }
            if (!is("]"))
                expect(",");
        }
        return n;
    }

    Node* parseObjectLiteral()
    {
        Node* n = make(NodeKind::Object);
        expect("{");
        while (!eat("}")) {
            Node* prop = make(NodeKind::Property, "init");
            if (eat("...")) {
                prop->text = "spread";
                prop->b = parseAssignment();
                n->list.push_back(prop);
                if (!is("}"))
                    expect(",");
                continue;
            }
            bool isAsync = false, generator = false;
            if (isWord("async") && !isAhead(1, ",") && !isAhead(1, ":") && !isAhead(1, "(") && !isAhead(1, "}") && !ahead(1).newlineBefore) {
                advance();
                isAsync = true;
            }
            if (eat("*"))
                generator = true;
            if ((isWord("get") || isWord("set")) && !isAhead(1, ",") && !isAhead(1, ":") && !isAhead(1, "(") && !isAhead(1, "}"))
                prop->text = advance().value;
            bool shorthandPossible = cur().type == TokenType::Identifier && (isAhead(1, ",") || isAhead(1, "}") || isAhead(1, "="));
            std::string name = cur().value;
            prop->a = parsePropertyKey(prop->flag);
            if (is("(")) {
                Node* fn = make(NodeKind::Function);
                fn->flag = generator;
                fn->flag2 = isAsync;
                parseFunctionRest(fn);
                prop->b = fn;
                if (prop->text == "init")
                    prop->text = "method";
            } else if (prop->text == "get" || prop->text == "set") {
                fail("expected '(' after getter/setter name");
            } else if (eat(":")) {
                prop->b = parseAssignment();
            } else if (shorthandPossible) {
                prop->flag2 = true; // shorthand
                if (name == "arguments") {
                    for (auto it = m_functions.rbegin(); it != m_functions.rend(); ++it) {
                        if ((*it)->kind != NodeKind::Arrow) {
                            (*it)->usesArguments = true;
                            break;
                        }
                    }
                }
                Node* value = make(NodeKind::Identifier, name);
                if (is("=")) { // {a = 1} is only valid as a pattern
                    advance();
                    Node* assign = make(NodeKind::Assign, "=");
                    assign->a = value;
                    assign->b = parseAssignment();
                    value = assign;
                }
                prop->b = value;
            } else {
                fail("expected ':' in object literal");
            }
            n->list.push_back(prop);
            if (!is("}"))
                expect(",");
        }
        return n;
    }

    Program& m_program;
    std::vector<Token> m_tokens;
    size_t m_pos = 0;
    std::vector<Node*> m_functions; // enclosing non-arrow functions (Program at the bottom)
};

} // namespace

std::shared_ptr<Program> parse(std::string_view source, std::string name)
{
    auto program = std::make_shared<Program>();
    program->name = std::move(name);
    Lexer lexer(source, 1);
    Parser parser(*program, lexer.run());
    program->root = parser.parseProgram();
    return program;
}

} // namespace talon::js
