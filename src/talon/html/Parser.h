#pragma once

#include <memory>
#include <string_view>
#include <vector>

#include "talon/dom/Node.h"
#include "talon/html/Tokenizer.h"

namespace talon::html {

// Builds a DOM tree from HTML, following the shape of the WHATWG tree
// construction algorithm: it fixes up broken markup the way browsers do
// (implied <html>/<head>/<body>, unclosed <p>/<li>/<td>, stray end tags...).
//
// Not implemented yet: table/select insertion modes, the adoption agency
// algorithm for misnested formatting tags (<b><i></b></i>), foster
// parenting, SVG/MathML foreign content and <template>.
// Parses an HTML fragment (innerHTML) into nodes, as if inside <body>.
std::vector<std::unique_ptr<dom::Node>> parseFragment(std::string_view html);

class Parser {
public:
    explicit Parser(std::string_view input);

    std::unique_ptr<dom::Document> parse();

private:
    enum class Mode { Initial, BeforeHead, InHead, AfterHead, InBody };
    enum class Scope { Default, Button, ListItem, Table };

    void process(Token& token);
    void processLeadingWhitespace(std::string_view whitespace);

    // Each returns true if the token must be reprocessed in the new mode.
    bool handleInitial(Token& token);
    bool handleBeforeHead(Token& token);
    bool handleInHead(Token& token);
    bool handleAfterHead(Token& token);
    bool handleInBody(Token& token);
    void handleStartTagInBody(Token& token);
    void handleEndTagInBody(const Token& token);

    dom::Node* insertionParent();
    dom::Element* currentElement() const { return m_stack.empty() ? nullptr : m_stack.back(); }
    dom::Element* insertElement(Token& token);
    dom::Element* insertElement(std::string_view name);
    void insertText(std::string_view text);
    void insertComment(std::string data);
    void mergeAttributes(dom::Element* element, Token& token);

    bool hasInScope(std::string_view name, Scope scope = Scope::Default) const;
    void popUntil(std::string_view name);
    void closeParagraphIfInButtonScope();
    bool inForeignContent() const; // inside <svg> or <math>

    Tokenizer m_tokenizer;
    std::unique_ptr<dom::Document> m_document;
    std::vector<dom::Element*> m_stack; // stack of open elements
    dom::Element* m_html = nullptr;
    dom::Element* m_head = nullptr;
    dom::Element* m_body = nullptr;
    Mode m_mode = Mode::Initial;
    bool m_skipNextNewline = false; // a newline right after <pre> is ignored
};

// Elements that never have children or an end tag (<br>, <img>, ...).
bool isVoidElement(std::string_view name);

} // namespace talon::html
