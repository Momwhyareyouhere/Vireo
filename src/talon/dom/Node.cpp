#include "talon/dom/Node.h"

#include <ostream>

namespace talon::dom {

const std::string* Element::getAttribute(std::string_view name) const
{
    for (const auto& attribute : m_attributes) {
        if (attribute.name == name)
            return &attribute.value;
    }
    return nullptr;
}

void Element::setAttribute(std::string_view name, std::string value)
{
    for (auto& attribute : m_attributes) {
        if (attribute.name == name) {
            attribute.value = std::move(value);
            if (name == "class")
                updateClassList();
            return;
        }
    }
    m_attributes.push_back({ std::string(name), std::move(value) });
    if (name == "class")
        updateClassList();
}

bool Element::hasClass(std::string_view name) const
{
    for (const auto& c : m_classList) {
        if (c == name)
            return true;
    }
    return false;
}

void Element::updateClassList()
{
    m_classList.clear();
    const std::string* classes = getAttribute("class");
    if (!classes)
        return;
    std::string_view s = *classes;
    size_t pos = 0;
    while (pos < s.size()) {
        size_t start = s.find_first_not_of(" \t\n\r\f", pos);
        if (start == std::string_view::npos)
            break;
        size_t end = s.find_first_of(" \t\n\r\f", start);
        if (end == std::string_view::npos)
            end = s.size();
        m_classList.emplace_back(s.substr(start, end - start));
        pos = end;
    }
}

Element* Document::documentElement() const
{
    for (const auto& child : children()) {
        if (child->isElement())
            return static_cast<Element*>(child.get());
    }
    return nullptr;
}

namespace {

void writeEscaped(std::ostream& out, std::string_view text)
{
    for (char c : text) {
        switch (c) {
        case '\n': out << "\\n"; break;
        case '\t': out << "\\t"; break;
        case '\r': out << "\\r"; break;
        case '"': out << "\\\""; break;
        case '\\': out << "\\\\"; break;
        default: out << c;
        }
    }
}

} // namespace

void dumpTree(const Node& node, std::ostream& out, int depth)
{
    out << std::string(static_cast<size_t>(depth) * 2, ' ');

    switch (node.type()) {
    case NodeType::Document:
        out << "#document";
        break;
    case NodeType::DocumentType:
        out << "<!DOCTYPE " << static_cast<const DocumentType&>(node).name() << '>';
        break;
    case NodeType::Element: {
        const auto& element = static_cast<const Element&>(node);
        out << '<' << element.tagName();
        for (const auto& attribute : element.attributes()) {
            out << ' ' << attribute.name << "=\"";
            writeEscaped(out, attribute.value);
            out << '"';
        }
        out << '>';
        break;
    }
    case NodeType::Text:
        out << '"';
        writeEscaped(out, static_cast<const Text&>(node).data());
        out << '"';
        break;
    case NodeType::Comment:
        out << "<!-- ";
        writeEscaped(out, static_cast<const Comment&>(node).data());
        out << " -->";
        break;
    }
    out << '\n';

    for (const auto& child : node.children())
        dumpTree(*child, out, depth + 1);
}

} // namespace talon::dom
