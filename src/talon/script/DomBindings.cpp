#include "talon/script/DomBindings.h"

#include <algorithm>
#include <cmath>
#include <map>

#include "talon/css/Stylesheet.h"
#include "talon/html/Parser.h"
#include "talon/js/Builtins.h"

namespace talon::script {

using js::Realm;
using js::Value;
using js::builtins::arg;

namespace {

std::string lowercase(std::string_view s)
{
    std::string out(s);
    for (char& c : out)
        c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    return out;
}

std::string uppercase(std::string_view s)
{
    std::string out(s);
    for (char& c : out)
        c = static_cast<char>(c >= 'a' && c <= 'z' ? c - 32 : c);
    return out;
}

// backgroundColor -> background-color, cssFloat -> float, WebkitX -> -webkit-x
std::string kebab(std::string_view camel)
{
    if (camel == "cssFloat")
        return "float";
    if (camel.find('-') != std::string_view::npos)
        return std::string(camel);
    std::string out;
    for (size_t i = 0; i < camel.size(); ++i) {
        char c = camel[i];
        if (c >= 'A' && c <= 'Z') {
            out += '-';
            out += static_cast<char>(c + 32);
        } else {
            out += c;
        }
    }
    if (out.starts_with("webkit-") || out.starts_with("moz-") || out.starts_with("ms-"))
        out.insert(out.begin(), '-');
    return out;
}

// data-foo-bar <-> fooBar
std::string datasetAttribute(std::string_view key)
{
    std::string out = "data-";
    for (char c : key) {
        if (c >= 'A' && c <= 'Z') {
            out += '-';
            out += static_cast<char>(c + 32);
        } else {
            out += c;
        }
    }
    return out;
}

std::string datasetKey(std::string_view attribute)
{
    std::string out;
    for (size_t i = 5; i < attribute.size(); ++i) {
        if (attribute[i] == '-' && i + 1 < attribute.size() && attribute[i + 1] >= 'a' && attribute[i + 1] <= 'z') {
            out += static_cast<char>(attribute[++i] - 32);
        } else {
            out += attribute[i];
        }
    }
    return out;
}

bool isVoid(std::string_view tag)
{
    static const char* tags[] = { "area", "base", "br", "col", "embed", "hr", "img", "input", "link", "meta", "source", "track", "wbr" };
    return std::find(std::begin(tags), std::end(tags), tag) != std::end(tags);
}

std::string escapeText(std::string_view s, bool attribute)
{
    std::string out;
    for (char c : s) {
        if (c == '&')
            out += "&amp;";
        else if (c == '<' && !attribute)
            out += "&lt;";
        else if (c == '>' && !attribute)
            out += "&gt;";
        else if (c == '"' && attribute)
            out += "&quot;";
        else
            out += c;
    }
    return out;
}

bool isConnected(const dom::Node* node)
{
    for (const dom::Node* n = node; n; n = n->parent()) {
        if (n->type() == dom::NodeType::Document)
            return true;
    }
    return false;
}

std::string textOf(const dom::Node& node)
{
    if (node.isText())
        return static_cast<const dom::Text&>(node).data();
    std::string out;
    for (const auto& child : node.children()) {
        if (child->type() != dom::NodeType::Comment)
            out += textOf(*child);
    }
    return out;
}

const dom::Element* asElement(const dom::Node* n) { return n && n->isElement() ? static_cast<const dom::Element*>(n) : nullptr; }

dom::Element* findElement(dom::Node& root, const std::function<bool(const dom::Element&)>& test)
{
    for (const auto& child : root.children()) {
        if (child->isElement()) {
            auto& e = static_cast<dom::Element&>(*child);
            if (test(e))
                return &e;
        }
        if (auto* found = findElement(*child, test))
            return found;
    }
    return nullptr;
}

void collectElements(dom::Node& root, const std::function<bool(const dom::Element&)>& test, std::vector<dom::Element*>& out)
{
    for (const auto& child : root.children()) {
        if (child->isElement()) {
            auto& e = static_cast<dom::Element&>(*child);
            if (test(e))
                out.push_back(&e);
        }
        collectElements(*child, test, out);
    }
}

// The JavaScript object for a DOM node.
class NodeWrapper final : public js::HostObject {
public:
    NodeWrapper(js::Object* prototype, dom::Node* node, DomBindings* bindings)
        : HostObject(prototype, node, static_cast<int>(node->type())), m_bindings(bindings)
    {
    }
    ~NodeWrapper() override
    {
        if (m_bindings)
            m_bindings->forget(static_cast<dom::Node*>(host));
    }
    bool hostGet(Realm&, const std::string& key, Value& out) override
    {
        return m_bindings && m_bindings->get(static_cast<dom::Node*>(host), key, out);
    }
    bool hostSet(Realm&, const std::string& key, const Value& value) override
    {
        return m_bindings && m_bindings->set(static_cast<dom::Node*>(host), key, value);
    }
    DomBindings* m_bindings;
};

// element.style: reads and writes the style attribute.
class StyleDeclaration final : public js::HostObject {
public:
    StyleDeclaration(js::Object* prototype, dom::Element* element, DomBindings* bindings, bool computed)
        : HostObject(prototype, element, 100), m_bindings(bindings), m_computed(computed)
    {
    }
    dom::Element* element() const { return static_cast<dom::Element*>(host); }

    std::vector<css::Declaration> declarations() const
    {
        const std::string* text = element()->getAttribute("style");
        return text ? css::parseDeclarations(*text) : std::vector<css::Declaration> {};
    }
    void write(const std::vector<css::Declaration>& list)
    {
        std::string text;
        for (const auto& d : list)
            text += (text.empty() ? "" : " ") + d.property + ": " + d.value + (d.important ? " !important" : "") + ";";
        element()->setAttribute("style", text);
        m_bindings->changed();
    }
    std::string value(const std::string& property) const
    {
        if (m_computed) {
            const css::ComputedStyle* style = m_bindings->host().computedStyle(*element());
            const std::string* v = style ? style->get(property) : nullptr;
            return v ? *v : "";
        }
        std::string out;
        for (const auto& d : declarations()) {
            if (d.property == property)
                out = d.value;
        }
        return out;
    }
    void setValue(const std::string& property, const std::string& v, bool important = false)
    {
        if (m_computed)
            return;
        auto list = declarations();
        std::erase_if(list, [&](const css::Declaration& d) { return d.property == property; });
        if (!v.empty())
            list.push_back({ property, v, important });
        write(list);
    }

    bool hostGet(Realm&, const std::string& key, Value& out) override
    {
        if (key == "cssText" && !m_computed) {
            const std::string* text = element()->getAttribute("style");
            out = Value::string(text ? *text : "");
            return true;
        }
        if (key == "length") {
            out = Value::number(static_cast<double>(declarations().size()));
            return true;
        }
        if (js::isSymbolKey(key) || key == "getPropertyValue" || key == "setProperty" || key == "removeProperty" || key == "item" || key == "constructor"
            || key == "toString" || key == "valueOf" || key == "hasOwnProperty")
            return false;
        out = Value::string(value(kebab(key)));
        return true;
    }
    bool hostSet(Realm& r, const std::string& key, const Value& v) override
    {
        if (key == "cssText") {
            element()->setAttribute("style", r.toString(v));
            m_bindings->changed();
            return true;
        }
        setValue(kebab(key), v.isNullish() ? "" : r.toString(v));
        return true;
    }

private:
    DomBindings* m_bindings;
    bool m_computed;
};

// element.dataset
class Dataset final : public js::HostObject {
public:
    Dataset(js::Object* prototype, dom::Element* element, DomBindings* bindings) : HostObject(prototype, element, 101), m_bindings(bindings) {}
    dom::Element* element() const { return static_cast<dom::Element*>(host); }
    bool hostGet(Realm&, const std::string& key, Value& out) override
    {
        if (js::isSymbolKey(key))
            return false;
        const std::string* v = element()->getAttribute(datasetAttribute(key));
        if (!v)
            return false;
        out = Value::string(*v);
        return true;
    }
    bool hostSet(Realm& r, const std::string& key, const Value& v) override
    {
        element()->setAttribute(datasetAttribute(key), r.toString(v));
        m_bindings->changed();
        return true;
    }
    void hostKeys(std::vector<std::string>& out) override
    {
        for (const auto& a : element()->attributes()) {
            if (a.name.starts_with("data-"))
                out.push_back(datasetKey(a.name));
        }
    }

private:
    DomBindings* m_bindings;
};

} // namespace

// ---------------------------------------------------------------------------
// Wrappers
// ---------------------------------------------------------------------------

DomBindings::DomBindings(Realm& realm, dom::Document& document, ScriptHost& host) : m_realm(realm), m_document(document), m_host(host)
{
    install();
    installWindow();
    // Wrappers of nodes in the document stay alive (and keep their expando
    // properties and listeners) as long as the node is in the page.
    m_realm.traceRoots = [this](std::vector<js::Object*>& out) {
        for (const auto& [node, wrapper] : m_wrappers) {
            if (isConnected(node))
                out.push_back(wrapper);
        }
    };
}

DomBindings::~DomBindings()
{
    for (auto& [node, wrapper] : m_wrappers)
        static_cast<NodeWrapper*>(wrapper)->m_bindings = nullptr;
    m_realm.traceRoots = nullptr;
}

Value DomBindings::wrap(dom::Node* node)
{
    if (!node)
        return Value::null();
    if (auto it = m_wrappers.find(node); it != m_wrappers.end())
        return Value::object(it->second);
    js::Object* proto = nodePrototype;
    switch (node->type()) {
    case dom::NodeType::Document: proto = documentPrototype; break;
    case dom::NodeType::Element: proto = elementPrototype; break;
    case dom::NodeType::Text:
    case dom::NodeType::Comment: proto = textPrototype; break;
    default: break;
    }
    auto* w = m_realm.make<NodeWrapper>(proto, node, this);
    m_wrappers[node] = w;
    return Value::object(w);
}

dom::Node* DomBindings::unwrap(const Value& v) const
{
    if (!v.isObject())
        return nullptr;
    auto* w = dynamic_cast<NodeWrapper*>(v.asObject());
    return w && w->m_bindings == this ? static_cast<dom::Node*>(w->host) : nullptr;
}

dom::Element* DomBindings::unwrapElement(const Value& v) const
{
    dom::Node* n = unwrap(v);
    return n && n->isElement() ? static_cast<dom::Element*>(n) : nullptr;
}

void DomBindings::forget(dom::Node* node) { m_wrappers.erase(node); }

// ---------------------------------------------------------------------------
// Tree operations
// ---------------------------------------------------------------------------

void DomBindings::insert(dom::Node* parent, dom::Node* child, dom::Node* before)
{
    if (!parent || !child)
        m_realm.throwError(js::ErrorType::TypeError, "parameter is not of type 'Node'");
    for (dom::Node* a = parent; a; a = a->parent()) {
        if (a == child)
            m_realm.throwError(js::ErrorType::Error, "HierarchyRequestError: The new child element contains the parent.");
    }
    if (before && before->parent() != parent)
        m_realm.throwError(js::ErrorType::Error, "NotFoundError: The node before which the new node is to be inserted is not a child of this node.");
    if (child == before)
        return;
    auto* fragment = asElement(child);
    if (fragment && fragment->tagName() == "#document-fragment") {
        while (!child->children().empty()) {
            dom::Node* first = child->children().front().get();
            parent->insertBefore(child->removeChild(first), before);
        }
    } else {
        auto owned = m_document.take(child);
        if (!owned)
            return;
        parent->insertBefore(std::move(owned), before);
    }
    changed();
}

void DomBindings::remove(dom::Node* node)
{
    if (!node->parent())
        return;
    m_document.keep(node->parent()->removeChild(node));
    changed();
}

std::string DomBindings::serialize(const dom::Node& node, bool includeSelf) const
{
    std::string out;
    auto children = [&](const dom::Node& n) {
        for (const auto& c : n.children())
            out += serialize(*c, true);
    };
    if (!includeSelf) {
        children(node);
        return out;
    }
    switch (node.type()) {
    case dom::NodeType::Text: {
        const auto* parent = asElement(node.parent());
        bool raw = parent && (parent->tagName() == "script" || parent->tagName() == "style");
        const std::string& data = static_cast<const dom::Text&>(node).data();
        return raw ? data : escapeText(data, false);
    }
    case dom::NodeType::Comment:
        return "<!--" + static_cast<const dom::Comment&>(node).data() + "-->";
    case dom::NodeType::DocumentType:
        return "<!DOCTYPE " + static_cast<const dom::DocumentType&>(node).name() + ">";
    case dom::NodeType::Document:
        children(node);
        return out;
    case dom::NodeType::Element:
        break;
    }
    const auto& e = static_cast<const dom::Element&>(node);
    if (e.tagName() == "#document-fragment") {
        children(node);
        return out;
    }
    out = "<" + e.tagName();
    for (const auto& a : e.attributes())
        out += " " + a.name + "=\"" + escapeText(a.value, true) + "\"";
    out += ">";
    if (isVoid(e.tagName()))
        return out;
    children(node);
    return out + "</" + e.tagName() + ">";
}

void DomBindings::setInnerHtml(dom::Element* element, const std::string& html)
{
    while (!element->children().empty())
        m_document.keep(element->removeChild(element->children().front().get()));
    if (element->tagName() == "script" || element->tagName() == "style") {
        element->appendChild(std::make_unique<dom::Text>(html));
    } else {
        for (auto& node : html::parseFragment(html))
            element->insertBefore(std::move(node), nullptr);
    }
    changed();
}

std::vector<dom::Element*> DomBindings::querySelectorAll(dom::Node* root, const std::string& selectors, bool firstOnly)
{
    std::vector<css::Selector> parsed;
    // Split on top-level commas.
    int depth = 0;
    size_t start = 0;
    auto add = [&](size_t end) {
        std::string part = selectors.substr(start, end - start);
        auto s = css::parseSelector(part);
        if (!s)
            m_realm.throwError(js::ErrorType::SyntaxError, "'" + selectors + "' is not a valid selector");
        parsed.push_back(std::move(*s));
    };
    for (size_t i = 0; i < selectors.size(); ++i) {
        char c = selectors[i];
        if (c == '(' || c == '[')
            ++depth;
        else if (c == ')' || c == ']')
            --depth;
        else if (c == ',' && depth == 0) {
            add(i);
            start = i + 1;
        }
    }
    add(selectors.size());
    std::vector<dom::Element*> out;
    auto test = [&](const dom::Element& e) {
        return std::any_of(parsed.begin(), parsed.end(), [&](const css::Selector& s) { return css::matches(s, e); });
    };
    if (firstOnly) {
        if (auto* e = findElement(*root, test))
            out.push_back(e);
    } else {
        collectElements(*root, test, out);
    }
    return out;
}

// ---------------------------------------------------------------------------
// Properties
// ---------------------------------------------------------------------------

bool DomBindings::get(dom::Node* node, const std::string& key, Value& out)
{
    Realm& r = m_realm;
    auto element = [&]() -> dom::Element* { return node->isElement() ? static_cast<dom::Element*>(node) : nullptr; };
    auto list = [&](const std::vector<dom::Node*>& nodes) {
        std::vector<Value> items;
        for (dom::Node* n : nodes)
            items.push_back(wrap(n));
        return Value::object(r.newArray(std::move(items)));
    };
    auto sibling = [&](int direction, bool elementsOnly) -> dom::Node* {
        dom::Node* parent = node->parent();
        if (!parent)
            return nullptr;
        const auto& kids = parent->children();
        size_t i = parent->indexOf(node);
        if (i >= kids.size())
            return nullptr;
        for (long j = static_cast<long>(i) + direction; j >= 0 && j < static_cast<long>(kids.size()); j += direction) {
            dom::Node* n = kids[static_cast<size_t>(j)].get();
            if (!elementsOnly || n->isElement())
                return n;
        }
        return nullptr;
    };
    auto childElements = [&]() {
        std::vector<dom::Node*> kids;
        for (const auto& c : node->children()) {
            if (c->isElement())
                kids.push_back(c.get());
        }
        return kids;
    };
    auto cached = [&](const std::string& slot, const std::function<js::Object*()>& create) {
        Value w = wrap(node);
        js::Object* wrapper = w.asObject();
        if (const js::Property* p = wrapper->properties.find(slot))
            return p->value;
        js::Property p;
        p.value = Value::object(create());
        p.enumerable = false;
        wrapper->properties.set(slot, p);
        return p.value;
    };

    // --- Node ---
    if (key == "nodeType") {
        static const int types[] = { 9, 10, 1, 3, 8 };
        out = Value::number(types[static_cast<int>(node->type())]);
        return true;
    }
    if (key == "nodeName") {
        switch (node->type()) {
        case dom::NodeType::Element: out = Value::string(uppercase(static_cast<dom::Element*>(node)->tagName())); break;
        case dom::NodeType::Text: out = Value::string("#text"); break;
        case dom::NodeType::Comment: out = Value::string("#comment"); break;
        case dom::NodeType::Document: out = Value::string("#document"); break;
        case dom::NodeType::DocumentType: out = Value::string(static_cast<dom::DocumentType*>(node)->name()); break;
        }
        return true;
    }
    if (key == "parentNode") {
        out = wrap(node->parent());
        return true;
    }
    if (key == "parentElement") {
        out = node->parent() && node->parent()->isElement() ? wrap(node->parent()) : Value::null();
        return true;
    }
    if (key == "childNodes") {
        std::vector<dom::Node*> kids;
        for (const auto& c : node->children())
            kids.push_back(c.get());
        out = list(kids);
        return true;
    }
    if (key == "children") {
        out = list(childElements());
        return true;
    }
    if (key == "childElementCount") {
        out = Value::number(static_cast<double>(childElements().size()));
        return true;
    }
    if (key == "firstChild" || key == "lastChild") {
        const auto& kids = node->children();
        out = kids.empty() ? Value::null() : wrap(key == "firstChild" ? kids.front().get() : kids.back().get());
        return true;
    }
    if (key == "firstElementChild" || key == "lastElementChild") {
        auto kids = childElements();
        out = kids.empty() ? Value::null() : wrap(key == "firstElementChild" ? kids.front() : kids.back());
        return true;
    }
    if (key == "nextSibling" || key == "previousSibling" || key == "nextElementSibling" || key == "previousElementSibling") {
        out = wrap(sibling(key.starts_with("next") ? 1 : -1, key.ends_with("ElementSibling")));
        return true;
    }
    if (key == "ownerDocument") {
        out = node->type() == dom::NodeType::Document ? Value::null() : wrap(&m_document);
        return true;
    }
    if (key == "isConnected") {
        out = Value::boolean(isConnected(node));
        return true;
    }
    if (key == "textContent" || key == "innerText" || key == "outerText") {
        if (node->type() == dom::NodeType::Document) {
            out = Value::null();
            return true;
        }
        if (node->type() == dom::NodeType::Comment) {
            out = Value::string(static_cast<dom::Comment*>(node)->data());
            return true;
        }
        out = Value::string(textOf(*node));
        return true;
    }
    if (key == "nodeValue" || key == "data" || (key == "length" && !node->isElement() && node->type() != dom::NodeType::Document)) {
        if (node->isText()) {
            const std::string& d = static_cast<dom::Text*>(node)->data();
            out = key == "length" ? Value::number(static_cast<double>(js::toUtf16(d).size())) : Value::string(d);
        } else if (node->type() == dom::NodeType::Comment) {
            const std::string& d = static_cast<dom::Comment*>(node)->data();
            out = key == "length" ? Value::number(static_cast<double>(js::toUtf16(d).size())) : Value::string(d);
        } else {
            if (key == "data")
                return false;
            out = Value::null();
        }
        return true;
    }

    // --- Document ---
    if (node->type() == dom::NodeType::Document) {
        auto find = [&](const char* tag) -> dom::Element* {
            return findElement(m_document, [tag](const dom::Element& e) { return e.tagName() == tag; });
        };
        if (key == "documentElement") {
            out = wrap(m_document.documentElement());
            return true;
        }
        if (key == "head" || key == "body") {
            out = wrap(find(key.c_str()));
            return true;
        }
        if (key == "title") {
            dom::Element* t = find("title");
            std::string text = t ? textOf(*t) : "";
            // Collapse whitespace like browsers do.
            std::string collapsed;
            bool space = false;
            for (char c : text) {
                if (c == ' ' || c == '\n' || c == '\t' || c == '\r') {
                    space = !collapsed.empty();
                } else {
                    if (space)
                        collapsed += ' ';
                    space = false;
                    collapsed += c;
                }
            }
            out = Value::string(collapsed);
            return true;
        }
        if (key == "URL" || key == "documentURI" || key == "baseURI") {
            out = Value::string(m_host.documentUrl().serialize());
            return true;
        }
        if (key == "location") {
            out = r.get(Value::object(r.global), "location");
            return true;
        }
        if (key == "cookie") {
            out = Value::string(m_host.cookies());
            return true;
        }
        if (key == "defaultView") {
            out = Value::object(r.global);
            return true;
        }
        if (key == "activeElement" || key == "scrollingElement") {
            out = wrap(key == "activeElement" ? find("body") : m_document.documentElement());
            return true;
        }
        if (key == "forms" || key == "images" || key == "links" || key == "scripts") {
            std::vector<dom::Element*> found;
            collectElements(m_document, [&](const dom::Element& e) {
                if (key == "forms")
                    return e.tagName() == "form";
                if (key == "images")
                    return e.tagName() == "img";
                if (key == "scripts")
                    return e.tagName() == "script";
                return (e.tagName() == "a" || e.tagName() == "area") && e.hasAttribute("href");
            }, found);
            out = list(std::vector<dom::Node*>(found.begin(), found.end()));
            return true;
        }
        if (key == "readyState") {
            js::Property* p = wrap(node).asObject()->properties.find("\x01readyState");
            out = p ? p->value : Value::string("complete");
            return true;
        }
        static const std::map<std::string, std::string> fixed = {
            { "characterSet", "UTF-8" }, { "charset", "UTF-8" }, { "inputEncoding", "UTF-8" }, { "compatMode", "CSS1Compat" },
            { "contentType", "text/html" }, { "visibilityState", "visible" }, { "referrer", "" }, { "dir", "" },
        };
        if (auto it = fixed.find(key); it != fixed.end()) {
            out = Value::string(it->second);
            return true;
        }
        if (key == "hidden") {
            out = Value::boolean(false);
            return true;
        }
        if (key == "domain") {
            out = Value::string(m_host.documentUrl().host());
            return true;
        }
        return false;
    }

    dom::Element* e = element();
    if (!e)
        return false;
    const std::string& tag = e->tagName();
    auto attribute = [&](const char* name) {
        const std::string* v = e->getAttribute(name);
        return Value::string(v ? *v : "");
    };

    // --- Element ---
    if (key == "tagName") {
        out = Value::string(uppercase(tag));
        return true;
    }
    if (key == "localName") {
        out = Value::string(tag);
        return true;
    }
    if (key == "id" || key == "className" || key == "title" || key == "lang" || key == "name" || key == "rel" || key == "target" || key == "alt"
        || key == "placeholder" || key == "role" || key == "htmlFor" || key == "accessKey" || key == "autocomplete" || key == "download"
        || key == "media" || key == "charset" || key == "crossOrigin" || key == "integrity" || key == "referrerPolicy" || key == "srcset"
        || key == "sizes" || key == "loading" || key == "decoding" || key == "enctype" || key == "method" || key == "content" || key == "httpEquiv") {
        static const std::map<std::string, const char*> attributes = {
            { "className", "class" }, { "htmlFor", "for" }, { "accessKey", "accesskey" }, { "crossOrigin", "crossorigin" },
            { "referrerPolicy", "referrerpolicy" }, { "httpEquiv", "http-equiv" },
        };
        auto it = attributes.find(key);
        out = attribute(it != attributes.end() ? it->second : key.c_str());
        return true;
    }
    if (key == "type") {
        const std::string* v = e->getAttribute("type");
        out = Value::string(v ? lowercase(*v) : tag == "input" ? "text" : tag == "button" ? "submit" : tag == "select" ? "select-one" : "");
        return true;
    }
    if (key == "href" || key == "src" || key == "action" || key == "formAction" || key == "poster") {
        const std::string* v = e->getAttribute(key == "formAction" ? "formaction" : key);
        if (!v) {
            out = Value::string(key == "action" ? m_host.documentUrl().serialize() : "");
            return true;
        }
        auto url = net::URL::parse(*v, &m_host.documentUrl());
        out = Value::string(url ? url->serialize() : *v);
        return true;
    }
    if (key == "hidden" || key == "disabled" || key == "required" || key == "readOnly" || key == "multiple" || key == "autofocus" || key == "open"
        || key == "noValidate" || key == "defer" || key == "async" || key == "noModule" || key == "isContentEditable" || key == "draggable") {
        out = Value::boolean(e->hasAttribute(lowercase(key)));
        return true;
    }
    if (key == "checked") {
        out = Value::boolean(m_host.controlChecked(*e));
        return true;
    }
    if (key == "defaultChecked") {
        out = Value::boolean(e->hasAttribute("checked"));
        return true;
    }
    if (key == "selected") {
        dom::Node* select = e->parent();
        while (select && !(select->isElement() && static_cast<dom::Element*>(select)->tagName() == "select"))
            select = select->parent();
        if (select) {
            std::string optionValue = e->getAttribute("value") ? *e->getAttribute("value") : textOf(*e);
            out = Value::boolean(m_host.controlValue(*static_cast<dom::Element*>(select)) == optionValue);
        } else {
            out = Value::boolean(e->hasAttribute("selected"));
        }
        return true;
    }
    if (key == "value") {
        if (tag == "input" || tag == "textarea" || tag == "select")
            out = Value::string(m_host.controlValue(*e));
        else if (tag == "option")
            out = e->getAttribute("value") ? attribute("value") : Value::string(textOf(*e));
        else
            out = attribute("value");
        return true;
    }
    if (key == "defaultValue") {
        out = tag == "textarea" ? Value::string(textOf(*e)) : attribute("value");
        return true;
    }
    if (key == "options" && tag == "select") {
        std::vector<dom::Element*> found;
        collectElements(*e, [](const dom::Element& o) { return o.tagName() == "option"; }, found);
        out = list(std::vector<dom::Node*>(found.begin(), found.end()));
        return true;
    }
    if (key == "selectedIndex" && tag == "select") {
        std::vector<dom::Element*> found;
        collectElements(*e, [](const dom::Element& o) { return o.tagName() == "option"; }, found);
        std::string current = m_host.controlValue(*e);
        double index = -1;
        for (size_t i = 0; i < found.size(); ++i) {
            std::string v = found[i]->getAttribute("value") ? *found[i]->getAttribute("value") : textOf(*found[i]);
            if (v == current) {
                index = static_cast<double>(i);
                break;
            }
        }
        out = Value::number(index);
        return true;
    }
    if (key == "form") {
        dom::Node* n = e->parent();
        while (n && !(n->isElement() && static_cast<dom::Element*>(n)->tagName() == "form"))
            n = n->parent();
        out = wrap(n);
        return true;
    }
    if (key == "tabIndex") {
        const std::string* v = e->getAttribute("tabindex");
        out = Value::number(v ? js::stringToNumber(*v) : (tag == "a" || tag == "input" || tag == "button" || tag == "select" || tag == "textarea") ? 0 : -1);
        return true;
    }
    if (key == "innerHTML") {
        out = Value::string(serialize(*e, false));
        return true;
    }
    if (key == "outerHTML") {
        out = Value::string(serialize(*e, true));
        return true;
    }
    if (key == "attributes") {
        std::vector<Value> items;
        for (const auto& a : e->attributes()) {
            js::Object* attr = r.newObject();
            r.defineValue(attr, "name", Value::string(a.name), true);
            r.defineValue(attr, "value", Value::string(a.value), true);
            items.push_back(Value::object(attr));
        }
        out = Value::object(r.newArray(std::move(items)));
        return true;
    }
    if (key == "classList") {
        out = cached("\x01" "classList", [&] {
            js::Object* tokens = r.newObject();
            Value self = wrap(node);
            auto classes = [e]() { return e->classList(); };
            auto writeClasses = [this, e](const std::vector<std::string>& names) {
                std::string v;
                for (const auto& n : names)
                    v += (v.empty() ? "" : " ") + n;
                e->setAttribute("class", v);
                changed();
            };
            r.method(tokens, "contains", 1, [e](Realm& rr, const Value&, std::span<const Value> a, js::Object*) {
                return Value::boolean(e->hasClass(rr.toString(arg(a, 0))));
            });
            r.method(tokens, "add", 1, [classes, writeClasses](Realm& rr, const Value&, std::span<const Value> a, js::Object*) {
                auto names = classes();
                for (const Value& v : a) {
                    std::string n = rr.toString(v);
                    if (std::find(names.begin(), names.end(), n) == names.end())
                        names.push_back(n);
                }
                writeClasses(names);
                return Value::undefined();
            });
            r.method(tokens, "remove", 1, [classes, writeClasses](Realm& rr, const Value&, std::span<const Value> a, js::Object*) {
                auto names = classes();
                for (const Value& v : a)
                    std::erase(names, rr.toString(v));
                writeClasses(names);
                return Value::undefined();
            });
            r.method(tokens, "toggle", 1, [classes, writeClasses](Realm& rr, const Value&, std::span<const Value> a, js::Object*) {
                auto names = classes();
                std::string n = rr.toString(arg(a, 0));
                bool present = std::find(names.begin(), names.end(), n) != names.end();
                bool want = a.size() > 1 ? rr.toBoolean(a[1]) : !present;
                if (want && !present)
                    names.push_back(n);
                else if (!want && present)
                    std::erase(names, n);
                writeClasses(names);
                return Value::boolean(want);
            });
            r.method(tokens, "replace", 2, [classes, writeClasses](Realm& rr, const Value&, std::span<const Value> a, js::Object*) {
                auto names = classes();
                std::string from = rr.toString(arg(a, 0)), to = rr.toString(arg(a, 1));
                auto it = std::find(names.begin(), names.end(), from);
                if (it == names.end())
                    return Value::boolean(false);
                *it = to;
                writeClasses(names);
                return Value::boolean(true);
            });
            r.method(tokens, "item", 1, [classes](Realm& rr, const Value&, std::span<const Value> a, js::Object*) {
                auto names = classes();
                double i = rr.toIntegerOrInfinity(arg(a, 0));
                return i >= 0 && i < static_cast<double>(names.size()) ? Value::string(names[static_cast<size_t>(i)]) : Value::null();
            });
            r.defineAccessor(tokens, "length", [classes](Realm&, const Value&, std::span<const Value>, js::Object*) {
                return Value::number(static_cast<double>(classes().size()));
            });
            r.defineAccessor(tokens, "value", [e](Realm&, const Value&, std::span<const Value>, js::Object*) {
                const std::string* v = e->getAttribute("class");
                return Value::string(v ? *v : "");
            });
            r.method(tokens, "toString", 0, [e](Realm&, const Value&, std::span<const Value>, js::Object*) {
                const std::string* v = e->getAttribute("class");
                return Value::string(v ? *v : "");
            });
            r.method(tokens, r.symbolIterator, 0, [classes](Realm& rr, const Value&, std::span<const Value>, js::Object*) {
                std::vector<Value> items;
                for (const auto& n : classes())
                    items.push_back(Value::string(n));
                return rr.makeIterator(Value::object(rr.newArray(std::move(items))), js::Iterator::Kind::Values);
            });
            tokens->internal = self; // keeps the element's wrapper alive
            return tokens;
        });
        return true;
    }
    if (key == "style") {
        out = cached("\x01style", [&] { return static_cast<js::Object*>(r.make<StyleDeclaration>(r.objectPrototype, e, this, false)); });
        return true;
    }
    if (key == "dataset") {
        out = cached("\x01" "dataset", [&] { return static_cast<js::Object*>(r.make<Dataset>(r.objectPrototype, e, this)); });
        return true;
    }
    // Layout
    if (key == "offsetWidth" || key == "offsetHeight" || key == "clientWidth" || key == "clientHeight" || key == "scrollWidth" || key == "scrollHeight"
        || key == "offsetTop" || key == "offsetLeft") {
        auto box = m_host.elementBox(*e);
        float v = 0;
        if (box) {
            if (key.ends_with("Width"))
                v = box->width;
            else if (key.ends_with("Height"))
                v = box->height;
            else
                v = key == "offsetTop" ? box->y : box->x;
        }
        out = Value::number(std::round(v));
        return true;
    }
    if (key == "clientTop" || key == "clientLeft" || key == "scrollTop" || key == "scrollLeft") {
        out = Value::number(0);
        return true;
    }
    if (key == "offsetParent") {
        out = r.get(wrap(&m_document), "body");
        return true;
    }
    return false;
}

bool DomBindings::set(dom::Node* node, const std::string& key, const Value& value)
{
    Realm& r = m_realm;
    if (key == "textContent" || key == "innerText" || ((key == "nodeValue" || key == "data") && !node->isElement())) {
        std::string text = value.isNullish() ? "" : r.toString(value);
        if (node->isText()) {
            static_cast<dom::Text*>(node)->setData(text);
        } else if (node->type() == dom::NodeType::Comment) {
            static_cast<dom::Comment*>(node)->setData(text);
        } else if (node->isElement() && (key == "textContent" || key == "innerText")) {
            while (!node->children().empty())
                m_document.keep(node->removeChild(node->children().front().get()));
            if (!text.empty())
                node->appendChild(std::make_unique<dom::Text>(text));
        } else {
            return false;
        }
        changed();
        return true;
    }
    if (node->type() == dom::NodeType::Document) {
        if (key == "title") {
            dom::Element* t = findElement(m_document, [](const dom::Element& e) { return e.tagName() == "title"; });
            if (t)
                set(t, "textContent", value);
            return true;
        }
        if (key == "cookie") {
            m_host.setCookie(r.toString(value));
            return true;
        }
        if (key == "location") {
            r.set(r.get(Value::object(r.global), "location"), "href", value);
            return true;
        }
        return false;
    }
    if (!node->isElement())
        return false;
    auto* e = static_cast<dom::Element*>(node);
    std::string text = value.isNullish() ? "" : r.toString(value);
    if (key == "innerHTML") {
        setInnerHtml(e, text);
        return true;
    }
    if (key == "outerHTML") {
        if (dom::Node* parent = e->parent()) {
            auto nodes = html::parseFragment(text);
            for (auto& n : nodes)
                parent->insertBefore(std::move(n), e);
            remove(e);
        }
        return true;
    }
    static const std::map<std::string, const char*> reflected = {
        { "id", "id" }, { "className", "class" }, { "title", "title" }, { "lang", "lang" }, { "name", "name" }, { "rel", "rel" },
        { "target", "target" }, { "alt", "alt" }, { "placeholder", "placeholder" }, { "href", "href" }, { "src", "src" }, { "type", "type" },
        { "htmlFor", "for" }, { "action", "action" }, { "method", "method" }, { "srcset", "srcset" }, { "role", "role" }, { "content", "content" },
        { "media", "media" }, { "loading", "loading" }, { "sizes", "sizes" }, { "poster", "poster" }, { "download", "download" },
    };
    if (auto it = reflected.find(key); it != reflected.end()) {
        e->setAttribute(it->second, text);
        changed();
        return true;
    }
    if (key == "hidden" || key == "disabled" || key == "required" || key == "readOnly" || key == "multiple" || key == "open" || key == "autofocus") {
        if (r.toBoolean(value))
            e->setAttribute(lowercase(key), "");
        else
            e->removeAttribute(lowercase(key));
        changed();
        return true;
    }
    if (key == "value") {
        const std::string& tag = e->tagName();
        if (tag == "input" || tag == "textarea" || tag == "select")
            m_host.setControlValue(*e, text);
        else
            e->setAttribute("value", text);
        changed();
        return true;
    }
    if (key == "checked") {
        m_host.setControlChecked(*e, r.toBoolean(value));
        changed();
        return true;
    }
    if (key == "selectedIndex" && e->tagName() == "select") {
        std::vector<dom::Element*> found;
        collectElements(*e, [](const dom::Element& o) { return o.tagName() == "option"; }, found);
        double i = r.toIntegerOrInfinity(value);
        if (i >= 0 && i < static_cast<double>(found.size())) {
            dom::Element* o = found[static_cast<size_t>(i)];
            m_host.setControlValue(*e, o->getAttribute("value") ? *o->getAttribute("value") : textOf(*o));
            changed();
        }
        return true;
    }
    if (key == "style") {
        e->setAttribute("style", text);
        changed();
        return true;
    }
    if (key == "tabIndex") {
        e->setAttribute("tabindex", text);
        return true;
    }
    if (key == "scrollTop" || key == "scrollLeft")
        return true;
    return false;
}

} // namespace talon::script
