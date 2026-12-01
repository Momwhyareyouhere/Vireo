#include "talon/html/Parser.h"

#include <algorithm>
#include <initializer_list>
#include <utility>

namespace talon::html {

using dom::Element;

namespace {

bool isOneOf(std::string_view name, std::initializer_list<std::string_view> list)
{
    return std::find(list.begin(), list.end(), name) != list.end();
}

bool isHeading(std::string_view name)
{
    return name.size() == 2 && name[0] == 'h' && name[1] >= '1' && name[1] <= '6';
}

// "Special" elements per the spec: generic end tags can't close past these.
bool isSpecial(std::string_view name)
{
    return isHeading(name)
        || isOneOf(name, { "address", "applet", "area", "article", "aside", "base", "basefont", "bgsound",
                           "blockquote", "body", "br", "button", "caption", "center", "col", "colgroup",
                           "dd", "details", "dir", "div", "dl", "dt", "embed", "fieldset", "figcaption",
                           "figure", "footer", "form", "frame", "frameset", "head", "header", "hgroup",
                           "hr", "html", "iframe", "img", "input", "keygen", "li", "link", "listing",
                           "main", "marquee", "menu", "meta", "nav", "noembed", "noframes", "noscript",
                           "object", "ol", "p", "param", "plaintext", "pre", "script", "search",
                           "section", "select", "source", "style", "summary", "table", "tbody", "td",
                           "template", "textarea", "tfoot", "th", "thead", "title", "tr", "track",
                           "ul", "wbr", "xmp" });
}

// Start tags that implicitly close an open <p>.
bool closesParagraph(std::string_view name)
{
    return isHeading(name)
        || isOneOf(name, { "address", "article", "aside", "blockquote", "center", "details", "dialog",
                           "dir", "div", "dl", "fieldset", "figcaption", "figure", "footer", "form",
                           "header", "hgroup", "hr", "listing", "main", "menu", "nav", "ol", "p",
                           "pre", "search", "section", "summary", "table", "ul", "xmp" });
}

bool belongsInHead(std::string_view name)
{
    return isOneOf(name, { "base", "basefont", "bgsound", "link", "meta", "noframes", "script", "style",
                           "template", "title" });
}

bool isWhitespace(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\f' || c == '\r'; }

size_t leadingWhitespace(std::string_view text)
{
    size_t n = 0;
    while (n < text.size() && isWhitespace(text[n]))
        ++n;
    return n;
}

Token makeStartTag(std::string_view name)
{
    Token token;
    token.type = Token::Type::StartTag;
    token.name = std::string(name);
    return token;
}

} // namespace

bool isVoidElement(std::string_view name)
{
    return isOneOf(name, { "area", "base", "basefont", "bgsound", "br", "col", "embed", "frame", "hr",
                           "img", "input", "keygen", "link", "meta", "param", "source", "track", "wbr" });
}

Parser::Parser(std::string_view input)
    : m_tokenizer(input)
    , m_document(std::make_unique<dom::Document>())
{
}

std::unique_ptr<dom::Document> Parser::parse()
{
    for (;;) {
        Token token = m_tokenizer.next();
        bool done = token.type == Token::Type::EndOfFile;
        process(token);
        if (done)
            break;
    }
    return std::move(m_document);
}

void Parser::process(Token& token)
{
    // Before <body>, whitespace is handled separately from real content.
    if (token.type == Token::Type::Character && m_mode != Mode::InBody) {
        size_t n = leadingWhitespace(token.data);
        if (n > 0) {
            processLeadingWhitespace(std::string_view(token.data).substr(0, n));
            token.data.erase(0, n);
            if (token.data.empty())
                return;
        }
    }

    for (;;) {
        bool reprocess = false;
        switch (m_mode) {
        case Mode::Initial: reprocess = handleInitial(token); break;
        case Mode::BeforeHead: reprocess = handleBeforeHead(token); break;
        case Mode::InHead: reprocess = handleInHead(token); break;
        case Mode::AfterHead: reprocess = handleAfterHead(token); break;
        case Mode::InBody: reprocess = handleInBody(token); break;
        }
        if (!reprocess)
            return;
    }
}

void Parser::processLeadingWhitespace(std::string_view whitespace)
{
    if (m_mode == Mode::InHead || m_mode == Mode::AfterHead)
        insertText(whitespace);
    // Initial / BeforeHead: ignored.
}

bool Parser::handleInitial(Token& token)
{
    switch (token.type) {
    case Token::Type::Comment:
        m_document->appendChild(std::make_unique<dom::Comment>(std::move(token.data)));
        return false;
    case Token::Type::Doctype:
        m_document->appendChild(std::make_unique<dom::DocumentType>(std::move(token.name)));
        return false;
    case Token::Type::StartTag:
        if (token.name == "html") {
            m_html = insertElement(token);
            m_mode = Mode::BeforeHead;
            return false;
        }
        [[fallthrough]];
    default:
        m_html = insertElement("html");
        m_mode = Mode::BeforeHead;
        return true;
    }
}

bool Parser::handleBeforeHead(Token& token)
{
    switch (token.type) {
    case Token::Type::Comment:
        insertComment(std::move(token.data));
        return false;
    case Token::Type::Doctype:
        return false;
    case Token::Type::StartTag:
        if (token.name == "html") {
            mergeAttributes(m_html, token);
            return false;
        }
        if (token.name == "head") {
            m_head = insertElement(token);
            m_mode = Mode::InHead;
            return false;
        }
        break;
    case Token::Type::EndTag:
        if (!isOneOf(token.name, { "head", "body", "html", "br" }))
            return false;
        break;
    default:
        break;
    }
    m_head = insertElement("head");
    m_mode = Mode::InHead;
    return true;
}

bool Parser::handleInHead(Token& token)
{
    switch (token.type) {
    case Token::Type::Character:
        // Text inside <title>/<style>/<script> belongs to that element.
        if (currentElement() != m_head) {
            insertText(token.data);
            return false;
        }
        break;
    case Token::Type::Comment:
        insertComment(std::move(token.data));
        return false;
    case Token::Type::Doctype:
        return false;
    case Token::Type::StartTag:
        if (token.name == "html") {
            mergeAttributes(m_html, token);
            return false;
        }
        if (token.name == "head")
            return false;
        if (belongsInHead(token.name)) {
            insertElement(token);
            return false;
        }
        break;
    case Token::Type::EndTag:
        if (token.name == "head") {
            popUntil("head");
            m_mode = Mode::AfterHead;
            return false;
        }
        if (currentElement() != m_head && currentElement()->tagName() == token.name) {
            m_stack.pop_back();
            return false;
        }
        if (!isOneOf(token.name, { "body", "html", "br" }))
            return false;
        break;
    case Token::Type::EndOfFile:
        break;
    }
    popUntil("head");
    m_mode = Mode::AfterHead;
    return true;
}

bool Parser::handleAfterHead(Token& token)
{
    switch (token.type) {
    case Token::Type::Comment:
        insertComment(std::move(token.data));
        return false;
    case Token::Type::Doctype:
        return false;
    case Token::Type::StartTag:
        if (token.name == "html") {
            mergeAttributes(m_html, token);
            return false;
        }
        if (token.name == "body") {
            m_body = insertElement(token);
            m_mode = Mode::InBody;
            return false;
        }
        if (token.name == "head")
            return false;
        if (belongsInHead(token.name)) {
            // e.g. <link> between </head> and <body>: it still goes into <head>.
            m_stack.push_back(m_head);
            insertElement(token);
            m_stack.erase(std::find(m_stack.begin(), m_stack.end(), m_head));
            return false;
        }
        break;
    case Token::Type::EndTag:
        if (!isOneOf(token.name, { "body", "html", "br" }))
            return false;
        break;
    default:
        break;
    }
    m_body = insertElement("body");
    m_mode = Mode::InBody;
    return true;
}

bool Parser::handleInBody(Token& token)
{
    bool skipNewline = std::exchange(m_skipNextNewline, false);

    switch (token.type) {
    case Token::Type::Character:
        if (skipNewline && !token.data.empty() && token.data.front() == '\n')
            token.data.erase(0, 1);
        if (!token.data.empty())
            insertText(token.data);
        break;
    case Token::Type::Comment:
        insertComment(std::move(token.data));
        break;
    case Token::Type::Doctype:
        break;
    case Token::Type::StartTag:
        handleStartTagInBody(token);
        break;
    case Token::Type::EndTag:
        handleEndTagInBody(token);
        break;
    case Token::Type::EndOfFile:
        break;
    }
    return false;
}

void Parser::handleStartTagInBody(Token& token)
{
    const std::string& name = token.name;

    if (name == "html") {
        mergeAttributes(m_html, token);
        return;
    }
    if (name == "body") {
        mergeAttributes(m_body, token);
        return;
    }
    if (name == "head")
        return;

    if (name == "li" || name == "dd" || name == "dt") {
        // A new list item closes the previous one, unless something
        // structural sits in between.
        for (size_t i = m_stack.size(); i-- > 0;) {
            const std::string& open = m_stack[i]->tagName();
            bool sameKind = name == "li" ? open == "li" : (open == "dd" || open == "dt");
            if (sameKind) {
                std::string target = open;
                popUntil(target);
                break;
            }
            if (isSpecial(open) && !isOneOf(open, { "address", "div", "p" }))
                break;
        }
        closeParagraphIfInButtonScope();
    } else if (closesParagraph(name)) {
        closeParagraphIfInButtonScope();
        if (isHeading(name) && isHeading(currentElement()->tagName()))
            m_stack.pop_back();
    } else if (name == "a") {
        if (hasInScope("a"))
            popUntil("a");
    } else if (name == "button") {
        if (hasInScope("button"))
            popUntil("button");
    } else if (name == "option" || name == "optgroup") {
        if (currentElement()->tagName() == "option")
            m_stack.pop_back();
    } else if (name == "td" || name == "th") {
        if (hasInScope("td", Scope::Table))
            popUntil("td");
        else if (hasInScope("th", Scope::Table))
            popUntil("th");
    } else if (name == "tr") {
        if (hasInScope("tr", Scope::Table))
            popUntil("tr");
    } else if (isOneOf(name, { "tbody", "thead", "tfoot" })) {
        for (std::string_view section : { "tbody", "thead", "tfoot" }) {
            if (hasInScope(section, Scope::Table))
                popUntil(section);
        }
    }

    bool skipNewline = isOneOf(name, { "pre", "listing", "textarea" });
    // In SVG and MathML, "<path/>" really is self-closing.
    bool selfClosing = token.selfClosing && (inForeignContent() || name == "svg" || name == "math");
    Element* inserted = insertElement(token);
    if (selfClosing && !m_stack.empty() && m_stack.back() == inserted)
        m_stack.pop_back();
    m_skipNextNewline = skipNewline;
}

void Parser::handleEndTagInBody(const Token& token)
{
    const std::string& name = token.name;

    if (name == "body" || name == "html")
        return;

    if (name == "p") {
        if (hasInScope("p", Scope::Button)) {
            popUntil("p");
        } else {
            // A stray </p> creates an empty paragraph, like in every browser.
            insertElement("p");
            m_stack.pop_back();
        }
        return;
    }

    if (name == "br") {
        Token br = makeStartTag("br");
        insertElement(br);
        return;
    }

    if (name == "li") {
        if (hasInScope("li", Scope::ListItem))
            popUntil("li");
        return;
    }

    if (isHeading(name)) {
        bool anyHeadingInScope = false;
        for (std::string_view h : { "h1", "h2", "h3", "h4", "h5", "h6" })
            anyHeadingInScope = anyHeadingInScope || hasInScope(h);
        if (!anyHeadingInScope)
            return;
        while (!m_stack.empty()) {
            bool wasHeading = isHeading(m_stack.back()->tagName());
            m_stack.pop_back();
            if (wasHeading)
                break;
        }
        return;
    }

    if (isSpecial(name)) {
        if (hasInScope(name))
            popUntil(name);
        return;
    }

    // Any other end tag: close the nearest matching element, but never
    // close past a special element.
    for (size_t i = m_stack.size(); i-- > 0;) {
        if (m_stack[i]->tagName() == name) {
            m_stack.resize(i);
            return;
        }
        if (isSpecial(m_stack[i]->tagName()))
            return;
    }
}

dom::Node* Parser::insertionParent()
{
    if (m_stack.empty())
        return m_document.get();
    return m_stack.back();
}

Element* Parser::insertElement(Token& token)
{
    auto element = std::make_unique<Element>(token.name, std::move(token.attributes));
    Element* raw = insertionParent()->appendChild(std::move(element));
    if (!isVoidElement(token.name))
        m_stack.push_back(raw);
    return raw;
}

Element* Parser::insertElement(std::string_view name)
{
    Token token = makeStartTag(name);
    return insertElement(token);
}

void Parser::insertText(std::string_view text)
{
    dom::Node* parent = insertionParent();
    if (parent->type() == dom::NodeType::Document)
        return; // text is not allowed directly in the document
    if (dom::Node* last = parent->lastChild(); last && last->isText()) {
        static_cast<dom::Text*>(last)->appendData(text);
        return;
    }
    parent->appendChild(std::make_unique<dom::Text>(std::string(text)));
}

void Parser::insertComment(std::string data)
{
    insertionParent()->appendChild(std::make_unique<dom::Comment>(std::move(data)));
}

void Parser::mergeAttributes(Element* element, Token& token)
{
    if (!element)
        return;
    for (auto& attribute : token.attributes) {
        if (!element->hasAttribute(attribute.name))
            element->setAttribute(attribute.name, std::move(attribute.value));
    }
}

bool Parser::hasInScope(std::string_view name, Scope scope) const
{
    for (size_t i = m_stack.size(); i-- > 0;) {
        const std::string& tag = m_stack[i]->tagName();
        if (tag == name)
            return true;

        if (scope == Scope::Table) {
            if (isOneOf(tag, { "html", "table", "template" }))
                return false;
            continue;
        }
        if (isOneOf(tag, { "applet", "caption", "html", "table", "td", "th", "marquee", "object", "template" }))
            return false;
        if (scope == Scope::Button && tag == "button")
            return false;
        if (scope == Scope::ListItem && (tag == "ol" || tag == "ul"))
            return false;
    }
    return false;
}

void Parser::popUntil(std::string_view name)
{
    while (!m_stack.empty()) {
        bool found = m_stack.back()->tagName() == name;
        m_stack.pop_back();
        if (found)
            return;
    }
}

bool Parser::inForeignContent() const
{
    return std::any_of(m_stack.begin(), m_stack.end(), [](const Element* e) { return e->tagName() == "svg" || e->tagName() == "math"; });
}

void Parser::closeParagraphIfInButtonScope()
{
    if (hasInScope("p", Scope::Button))
        popUntil("p");
}

std::vector<std::unique_ptr<dom::Node>> parseFragment(std::string_view html)
{
    std::string source = "<!doctype html><html><head></head><body>";
    source += html;
    auto document = Parser(source).parse();
    std::vector<std::unique_ptr<dom::Node>> out;
    dom::Element* root = document->documentElement();
    if (!root)
        return out;
    dom::Node* body = nullptr;
    for (const auto& child : root->children()) {
        if (child->isElement() && static_cast<const dom::Element&>(*child).tagName() == "body")
            body = child.get();
    }
    if (!body)
        return out;
    while (!body->children().empty())
        out.push_back(body->removeChild(body->children().front().get()));
    return out;
}

} // namespace talon::html
