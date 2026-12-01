#pragma once

#include <iosfwd>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace talon::dom {

enum class NodeType { Document, DocumentType, Element, Text, Comment };

// Base of every node in the DOM tree. A node owns its children; the parent
// pointer is a non-owning back reference.
class Node {
public:
    explicit Node(NodeType type) : m_type(type) {}
    virtual ~Node() = default;

    Node(const Node&) = delete;
    Node& operator=(const Node&) = delete;

    NodeType type() const { return m_type; }
    bool isElement() const { return m_type == NodeType::Element; }
    bool isText() const { return m_type == NodeType::Text; }

    Node* parent() const { return m_parent; }
    const std::vector<std::unique_ptr<Node>>& children() const { return m_children; }
    Node* lastChild() const { return m_children.empty() ? nullptr : m_children.back().get(); }

    // For generated content (::before/::after): points at the element it
    // belongs to without becoming one of that element's children.
    void setParentWithoutAdopting(Node* parent) { m_parent = parent; }

    // Takes ownership of `child` and returns a typed pointer to it.
    template <typename T>
    T* appendChild(std::unique_ptr<T> child)
    {
        T* raw = child.get();
        static_cast<Node*>(raw)->m_parent = this;
        m_children.push_back(std::move(child));
        return raw;
    }

    // Script-driven changes. insertBefore with a null reference appends.
    Node* insertBefore(std::unique_ptr<Node> child, const Node* reference);
    std::unique_ptr<Node> removeChild(const Node* child);
    size_t indexOf(const Node* child) const;

private:
    NodeType m_type;
    Node* m_parent = nullptr;
    std::vector<std::unique_ptr<Node>> m_children;
};

struct Attribute {
    std::string name;
    std::string value;
};

class Element final : public Node {
public:
    explicit Element(std::string tagName, std::vector<Attribute> attributes = {})
        : Node(NodeType::Element)
        , m_tagName(std::move(tagName))
        , m_attributes(std::move(attributes))
    {
        updateClassList();
    }

    const std::string& tagName() const { return m_tagName; }
    const std::vector<Attribute>& attributes() const { return m_attributes; }

    const std::string* getAttribute(std::string_view name) const;
    bool hasAttribute(std::string_view name) const { return getAttribute(name) != nullptr; }
    void setAttribute(std::string_view name, std::string value);
    void removeAttribute(std::string_view name);

    // The words of the class attribute, split once up front because selector
    // matching checks classes constantly.
    const std::vector<std::string>& classList() const { return m_classList; }
    bool hasClass(std::string_view name) const;

private:
    void updateClassList();

    std::string m_tagName;
    std::vector<Attribute> m_attributes;
    std::vector<std::string> m_classList;
};

class Text final : public Node {
public:
    explicit Text(std::string data) : Node(NodeType::Text), m_data(std::move(data)) {}
    const std::string& data() const { return m_data; }
    void appendData(std::string_view more) { m_data.append(more); }
    void setData(std::string data) { m_data = std::move(data); }

private:
    std::string m_data;
};

class Comment final : public Node {
public:
    explicit Comment(std::string data) : Node(NodeType::Comment), m_data(std::move(data)) {}
    const std::string& data() const { return m_data; }
    void setData(std::string data) { m_data = std::move(data); }

private:
    std::string m_data;
};

class DocumentType final : public Node {
public:
    explicit DocumentType(std::string name) : Node(NodeType::DocumentType), m_name(std::move(name)) {}
    const std::string& name() const { return m_name; }

private:
    std::string m_name;
};

class Document final : public Node {
public:
    Document() : Node(NodeType::Document) {}

    // The root <html> element, or nullptr if there is none.
    Element* documentElement() const;

    // Nodes not in the tree (created by a script, or removed from it) are
    // kept here, so pointers to them stay valid while the page lives.
    Node* keep(std::unique_ptr<Node> node);
    // Takes a node out of the tree or the orphans, for moving elsewhere.
    std::unique_ptr<Node> take(Node* node);
    // Counts changes made by scripts (the page restyles when it moves).
    uint64_t version = 0;

private:
    std::vector<std::unique_ptr<Node>> m_orphans;
};

// Writes a human-readable, indented view of the tree (for debugging).
void dumpTree(const Node& node, std::ostream& out, int depth = 0);

} // namespace talon::dom
