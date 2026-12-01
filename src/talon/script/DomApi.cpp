// DOM methods (Node, Element, Document) and the window object.

#include <chrono>
#include <cmath>
#include <map>
#include <random>

#include "talon/css/Stylesheet.h"
#include "talon/html/Parser.h"
#include "talon/js/Builtins.h"
#include "talon/js/Promise.h"
#include "talon/script/DomBindings.h"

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

std::string base64Encode(const std::string& in)
{
    static const char* chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    size_t i = 0;
    for (; i + 2 < in.size(); i += 3) {
        uint32_t n = (static_cast<uint32_t>(static_cast<unsigned char>(in[i])) << 16) | (static_cast<uint32_t>(static_cast<unsigned char>(in[i + 1])) << 8)
            | static_cast<unsigned char>(in[i + 2]);
        out += { chars[n >> 18], chars[(n >> 12) & 63], chars[(n >> 6) & 63], chars[n & 63] };
    }
    if (i + 1 == in.size()) {
        uint32_t n = static_cast<uint32_t>(static_cast<unsigned char>(in[i])) << 16;
        out += { chars[n >> 18], chars[(n >> 12) & 63], '=', '=' };
    } else if (i + 2 == in.size()) {
        uint32_t n = (static_cast<uint32_t>(static_cast<unsigned char>(in[i])) << 16) | (static_cast<uint32_t>(static_cast<unsigned char>(in[i + 1])) << 8);
        out += { chars[n >> 18], chars[(n >> 12) & 63], chars[(n >> 6) & 63], '=' };
    }
    return out;
}

std::optional<std::string> base64Decode(const std::string& in)
{
    auto value = [](char c) {
        return c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 : c >= '0' && c <= '9' ? c - '0' + 52 : c == '+' ? 62 : c == '/' ? 63 : -1;
    };
    std::string out;
    uint32_t buffer = 0;
    int bits = 0;
    for (char c : in) {
        if (c == '=' || c == ' ' || c == '\n' || c == '\t' || c == '\r')
            continue;
        int v = value(c);
        if (v < 0)
            return std::nullopt;
        buffer = (buffer << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out += static_cast<char>((buffer >> bits) & 0xFF);
        }
    }
    return out;
}

class StorageObject final : public js::HostObject {
public:
    explicit StorageObject(js::Object* prototype) : HostObject(prototype, nullptr, 102) {}
    std::map<std::string, std::string> items;
    bool hostGet(Realm&, const std::string& key, Value& out) override
    {
        if (key == "length") {
            out = Value::number(static_cast<double>(items.size()));
            return true;
        }
        auto it = items.find(key);
        if (it == items.end())
            return false;
        out = Value::string(it->second);
        return true;
    }
    void hostKeys(std::vector<std::string>& out) override
    {
        for (const auto& [k, v] : items)
            out.push_back(k);
    }
};

class ComputedStyleView final : public js::HostObject {
public:
    ComputedStyleView(js::Object* prototype, dom::Element* element, ScriptHost& scriptHost) : HostObject(prototype, element, 103), m_host(scriptHost) {}
    static std::string kebab(std::string_view camel)
    {
        if (camel == "cssFloat")
            return "float";
        std::string out;
        for (char c : camel) {
            if (c >= 'A' && c <= 'Z') {
                out += '-';
                out += static_cast<char>(c + 32);
            } else {
                out += c;
            }
        }
        return out;
    }
    std::string value(const std::string& property) const
    {
        const css::ComputedStyle* style = m_host.computedStyle(*static_cast<dom::Element*>(host));
        const std::string* v = style ? style->get(property) : nullptr;
        if (v)
            return *v;
        static const std::map<std::string, std::string> initial = {
            { "display", "inline" }, { "position", "static" }, { "visibility", "visible" }, { "opacity", "1" }, { "float", "none" },
            { "overflow", "visible" }, { "transform", "none" }, { "box-sizing", "content-box" }, { "z-index", "auto" },
        };
        auto it = initial.find(property);
        return it == initial.end() ? "" : it->second;
    }
    bool hostGet(Realm&, const std::string& key, Value& out) override
    {
        if (js::isSymbolKey(key) || key == "getPropertyValue" || key == "constructor" || key == "toString" || key == "valueOf" || key == "hasOwnProperty")
            return false;
        out = Value::string(value(kebab(key)));
        return true;
    }

private:
    ScriptHost& m_host;
};

} // namespace

void DomBindings::install()
{
    Realm& r = m_realm;
    nodePrototype = r.newObject();
    elementPrototype = r.make<js::Object>(js::Class::Object, nodePrototype);
    documentPrototype = r.make<js::Object>(js::Class::Object, nodePrototype);
    textPrototype = r.make<js::Object>(js::Class::Object, nodePrototype);

    auto illegal = [](Realm& rr, const Value&, std::span<const Value>, js::Object*) -> Value {
        rr.throwError(js::ErrorType::TypeError, "Illegal constructor");
    };
    js::builtins::defineConstructor(r, "Node", 0, nodePrototype, illegal);
    js::builtins::defineConstructor(r, "Element", 0, elementPrototype, illegal);
    js::builtins::defineConstructor(r, "Document", 0, documentPrototype, illegal);
    js::builtins::defineConstructor(r, "CharacterData", 0, textPrototype, illegal);
    js::Object* elementCtor = r.get(Value::object(r.global), "Element").asObject();
    // Every HTML element type shares Element.prototype here, so instanceof
    // checks against any of them pass for elements.
    for (const char* name : { "HTMLElement", "HTMLDivElement", "HTMLSpanElement", "HTMLAnchorElement", "HTMLImageElement", "HTMLInputElement",
                              "HTMLButtonElement", "HTMLFormElement", "HTMLSelectElement", "HTMLTextAreaElement", "HTMLIFrameElement",
                              "HTMLScriptElement", "HTMLLinkElement", "HTMLStyleElement", "HTMLCanvasElement", "HTMLVideoElement", "HTMLMediaElement",
                              "HTMLTemplateElement", "HTMLBodyElement", "HTMLHeadElement", "HTMLHtmlElement", "HTMLParagraphElement",
                              "HTMLLIElement", "HTMLUListElement", "HTMLTableElement", "HTMLOptionElement", "HTMLLabelElement", "SVGElement",
                              "HTMLUnknownElement", "HTMLMetaElement", "HTMLDetailsElement", "HTMLDialogElement" })
        r.defineValue(r.global, name, Value::object(elementCtor));
    for (const char* name : { "Text", "Comment" })
        r.defineValue(r.global, name, r.get(Value::object(r.global), "CharacterData"));
    r.defineValue(r.global, "HTMLDocument", r.get(Value::object(r.global), "Document"));
    for (auto [name, value] : { std::pair { "ELEMENT_NODE", 1 }, { "TEXT_NODE", 3 }, { "COMMENT_NODE", 8 }, { "DOCUMENT_NODE", 9 }, { "DOCUMENT_FRAGMENT_NODE", 11 } })
        r.defineValue(r.get(Value::object(r.global), "Node").asObject(), name, Value::number(value));

    auto self = [this](Realm& rr, const Value& v) {
        dom::Node* n = unwrap(v);
        if (!n)
            rr.throwError(js::ErrorType::TypeError, "Illegal invocation");
        return n;
    };
    auto selfElement = [this](Realm& rr, const Value& v) {
        dom::Element* e = unwrapElement(v);
        if (!e)
            rr.throwError(js::ErrorType::TypeError, "Illegal invocation");
        return e;
    };
    // Nodes, or strings turned into text nodes (append, prepend, before...).
    auto nodesFrom = [this](Realm& rr, std::span<const Value> args) {
        std::vector<dom::Node*> nodes;
        for (const Value& v : args) {
            dom::Node* n = unwrap(v);
            if (!n)
                n = m_document.keep(std::make_unique<dom::Text>(rr.toString(v)));
            nodes.push_back(n);
        }
        return nodes;
    };

    // --- Node ---
    js::Object* np = nodePrototype;
    r.method(np, "appendChild", 1, [this, self](Realm& rr, const Value& t, std::span<const Value> a, js::Object*) {
        insert(self(rr, t), unwrap(arg(a, 0)), nullptr);
        return arg(a, 0);
    });
    r.method(np, "insertBefore", 2, [this, self](Realm& rr, const Value& t, std::span<const Value> a, js::Object*) {
        insert(self(rr, t), unwrap(arg(a, 0)), unwrap(arg(a, 1)));
        return arg(a, 0);
    });
    r.method(np, "removeChild", 1, [this, self](Realm& rr, const Value& t, std::span<const Value> a, js::Object*) {
        dom::Node* child = unwrap(arg(a, 0));
        if (!child || child->parent() != self(rr, t))
            rr.throwError(js::ErrorType::Error, "NotFoundError: The node to be removed is not a child of this node.");
        remove(child);
        return arg(a, 0);
    });
    r.method(np, "replaceChild", 2, [this, self](Realm& rr, const Value& t, std::span<const Value> a, js::Object*) {
        dom::Node* parent = self(rr, t);
        dom::Node* replacement = unwrap(arg(a, 0));
        dom::Node* old = unwrap(arg(a, 1));
        if (!old || old->parent() != parent)
            rr.throwError(js::ErrorType::Error, "NotFoundError: The node to be replaced is not a child of this node.");
        insert(parent, replacement, old);
        remove(old);
        return arg(a, 1);
    });
    r.method(np, "cloneNode", 1, [this, self](Realm& rr, const Value& t, std::span<const Value> a, js::Object*) {
        dom::Node* n = self(rr, t);
        std::function<std::unique_ptr<dom::Node>(const dom::Node&)> clone = [&](const dom::Node& src) -> std::unique_ptr<dom::Node> {
            std::unique_ptr<dom::Node> copy;
            if (src.isElement()) {
                const auto& e = static_cast<const dom::Element&>(src);
                copy = std::make_unique<dom::Element>(e.tagName(), e.attributes());
            } else if (src.isText()) {
                copy = std::make_unique<dom::Text>(static_cast<const dom::Text&>(src).data());
            } else if (src.type() == dom::NodeType::Comment) {
                copy = std::make_unique<dom::Comment>(static_cast<const dom::Comment&>(src).data());
            } else {
                copy = std::make_unique<dom::Element>("#document-fragment");
            }
            if (rr.toBoolean(arg(a, 0))) {
                for (const auto& c : src.children())
                    copy->insertBefore(clone(*c), nullptr);
            }
            return copy;
        };
        return wrap(m_document.keep(clone(*n)));
    });
    r.method(np, "contains", 1, [this, self](Realm& rr, const Value& t, std::span<const Value> a, js::Object*) {
        dom::Node* me = self(rr, t);
        for (dom::Node* n = unwrap(arg(a, 0)); n; n = n->parent()) {
            if (n == me)
                return Value::boolean(true);
        }
        return Value::boolean(false);
    });
    r.method(np, "hasChildNodes", 0, [self](Realm& rr, const Value& t, std::span<const Value>, js::Object*) {
        return Value::boolean(!self(rr, t)->children().empty());
    });
    r.method(np, "getRootNode", 0, [this, self](Realm& rr, const Value& t, std::span<const Value>, js::Object*) {
        dom::Node* n = self(rr, t);
        while (n->parent())
            n = n->parent();
        return wrap(n);
    });
    r.method(np, "isSameNode", 1, [this, self](Realm& rr, const Value& t, std::span<const Value> a, js::Object*) {
        return Value::boolean(self(rr, t) == unwrap(arg(a, 0)));
    });
    r.method(np, "normalize", 0, [](Realm&, const Value&, std::span<const Value>, js::Object*) { return Value::undefined(); });

    // --- ParentNode / ChildNode (on Node.prototype, so documents and elements share them) ---
    r.method(np, "querySelector", 1, [this, self](Realm& rr, const Value& t, std::span<const Value> a, js::Object*) {
        auto found = querySelectorAll(self(rr, t), rr.toString(arg(a, 0)), true);
        return found.empty() ? Value::null() : wrap(found[0]);
    });
    r.method(np, "querySelectorAll", 1, [this, self](Realm& rr, const Value& t, std::span<const Value> a, js::Object*) {
        std::vector<Value> items;
        for (dom::Element* e : querySelectorAll(self(rr, t), rr.toString(arg(a, 0)), false))
            items.push_back(wrap(e));
        js::Object* list = rr.newArray(std::move(items));
        rr.method(list, "item", 1, [](Realm& r2, const Value& l, std::span<const Value> ia, js::Object*) { return r2.get(l, r2.toPropertyKey(arg(ia, 0))); });
        return Value::object(list);
    });
    auto collect = [this, self](const std::function<bool(const dom::Element&, Realm&, std::span<const Value>)>& test) {
        return [this, self, test](Realm& rr, const Value& t, std::span<const Value> a, js::Object*) {
            std::vector<Value> items;
            std::function<void(dom::Node&)> walk = [&](dom::Node& n) {
                for (const auto& c : n.children()) {
                    if (c->isElement() && test(static_cast<const dom::Element&>(*c), rr, a))
                        items.push_back(wrap(c.get()));
                    walk(*c);
                }
            };
            walk(*self(rr, t));
            return Value::object(rr.newArray(std::move(items)));
        };
    };
    r.method(np, "getElementsByTagName", 1, collect([](const dom::Element& e, Realm& rr, std::span<const Value> a) {
        std::string tag = lowercase(rr.toString(arg(a, 0)));
        return tag == "*" || e.tagName() == tag;
    }));
    r.method(np, "getElementsByClassName", 1, collect([](const dom::Element& e, Realm& rr, std::span<const Value> a) {
        std::string names = rr.toString(arg(a, 0));
        size_t pos = 0;
        bool any = false;
        while (pos < names.size()) {
            size_t start = names.find_first_not_of(' ', pos);
            if (start == std::string::npos)
                break;
            size_t end = names.find(' ', start);
            std::string name = names.substr(start, end == std::string::npos ? std::string::npos : end - start);
            if (!e.hasClass(name))
                return false;
            any = true;
            pos = end == std::string::npos ? names.size() : end;
        }
        return any;
    }));
    r.method(np, "getElementsByName", 1, collect([](const dom::Element& e, Realm& rr, std::span<const Value> a) {
        const std::string* n = e.getAttribute("name");
        return n && *n == rr.toString(arg(a, 0));
    }));
    r.method(np, "append", 1, [this, self, nodesFrom](Realm& rr, const Value& t, std::span<const Value> a, js::Object*) {
        dom::Node* parent = self(rr, t);
        for (dom::Node* n : nodesFrom(rr, a))
            insert(parent, n, nullptr);
        return Value::undefined();
    });
    r.method(np, "prepend", 1, [this, self, nodesFrom](Realm& rr, const Value& t, std::span<const Value> a, js::Object*) {
        dom::Node* parent = self(rr, t);
        dom::Node* first = parent->children().empty() ? nullptr : parent->children().front().get();
        for (dom::Node* n : nodesFrom(rr, a))
            insert(parent, n, first);
        return Value::undefined();
    });
    r.method(np, "replaceChildren", 0, [this, self, nodesFrom](Realm& rr, const Value& t, std::span<const Value> a, js::Object*) {
        dom::Node* parent = self(rr, t);
        while (!parent->children().empty())
            remove(parent->children().front().get());
        for (dom::Node* n : nodesFrom(rr, a))
            insert(parent, n, nullptr);
        return Value::undefined();
    });
    r.method(np, "remove", 0, [this, self](Realm& rr, const Value& t, std::span<const Value>, js::Object*) {
        remove(self(rr, t));
        return Value::undefined();
    });
    auto sideInsert = [this, self, nodesFrom](bool after) {
        return [this, self, nodesFrom, after](Realm& rr, const Value& t, std::span<const Value> a, js::Object*) {
            dom::Node* me = self(rr, t);
            dom::Node* parent = me->parent();
            if (!parent)
                return Value::undefined();
            dom::Node* reference = me;
            if (after) {
                size_t i = parent->indexOf(me);
                reference = i + 1 < parent->children().size() ? parent->children()[i + 1].get() : nullptr;
            }
            for (dom::Node* n : nodesFrom(rr, a))
                insert(parent, n, reference);
            return Value::undefined();
        };
    };
    r.method(np, "before", 1, sideInsert(false));
    r.method(np, "after", 1, sideInsert(true));
    r.method(np, "replaceWith", 1, [this, self, nodesFrom](Realm& rr, const Value& t, std::span<const Value> a, js::Object*) {
        dom::Node* me = self(rr, t);
        dom::Node* parent = me->parent();
        if (!parent)
            return Value::undefined();
        for (dom::Node* n : nodesFrom(rr, a))
            insert(parent, n, me);
        remove(me);
        return Value::undefined();
    });

    // --- Element ---
    js::Object* ep = elementPrototype;
    r.method(ep, "getAttribute", 1, [selfElement](Realm& rr, const Value& t, std::span<const Value> a, js::Object*) {
        const std::string* v = selfElement(rr, t)->getAttribute(lowercase(rr.toString(arg(a, 0))));
        return v ? Value::string(*v) : Value::null();
    });
    r.method(ep, "setAttribute", 2, [this, selfElement](Realm& rr, const Value& t, std::span<const Value> a, js::Object*) {
        selfElement(rr, t)->setAttribute(lowercase(rr.toString(arg(a, 0))), rr.toString(arg(a, 1)));
        changed();
        return Value::undefined();
    });
    r.method(ep, "removeAttribute", 1, [this, selfElement](Realm& rr, const Value& t, std::span<const Value> a, js::Object*) {
        selfElement(rr, t)->removeAttribute(lowercase(rr.toString(arg(a, 0))));
        changed();
        return Value::undefined();
    });
    r.method(ep, "hasAttribute", 1, [selfElement](Realm& rr, const Value& t, std::span<const Value> a, js::Object*) {
        return Value::boolean(selfElement(rr, t)->hasAttribute(lowercase(rr.toString(arg(a, 0)))));
    });
    r.method(ep, "toggleAttribute", 1, [this, selfElement](Realm& rr, const Value& t, std::span<const Value> a, js::Object*) {
        dom::Element* e = selfElement(rr, t);
        std::string name = lowercase(rr.toString(arg(a, 0)));
        bool want = a.size() > 1 ? rr.toBoolean(a[1]) : !e->hasAttribute(name);
        if (want)
            e->setAttribute(name, e->getAttribute(name) ? *e->getAttribute(name) : "");
        else
            e->removeAttribute(name);
        changed();
        return Value::boolean(want);
    });
    r.method(ep, "getAttributeNames", 0, [selfElement](Realm& rr, const Value& t, std::span<const Value>, js::Object*) {
        std::vector<Value> names;
        for (const auto& at : selfElement(rr, t)->attributes())
            names.push_back(Value::string(at.name));
        return Value::object(rr.newArray(std::move(names)));
    });
    auto selectorTest = [this](Realm& rr, const Value& selectors, dom::Element* e) {
        // Match against the element's own root, so detached trees work too.
        dom::Node* root = e;
        while (root->parent())
            root = root->parent();
        auto found = querySelectorAll(root, rr.toString(selectors), false);
        return std::find(found.begin(), found.end(), e) != found.end();
    };
    r.method(ep, "matches", 1, [selfElement, selectorTest](Realm& rr, const Value& t, std::span<const Value> a, js::Object*) {
        return Value::boolean(selectorTest(rr, arg(a, 0), selfElement(rr, t)));
    });
    r.defineValue(ep, "webkitMatchesSelector", r.get(Value::object(ep), "matches"));
    r.method(ep, "closest", 1, [this, selfElement, selectorTest](Realm& rr, const Value& t, std::span<const Value> a, js::Object*) {
        for (dom::Node* n = selfElement(rr, t); n && n->isElement(); n = n->parent()) {
            if (selectorTest(rr, arg(a, 0), static_cast<dom::Element*>(n)))
                return wrap(n);
        }
        return Value::null();
    });
    r.method(ep, "getBoundingClientRect", 0, [this, selfElement](Realm& rr, const Value& t, std::span<const Value>, js::Object*) {
        auto box = m_host.elementBox(*selfElement(rr, t));
        js::Object* o = rr.newObject();
        float x = box ? box->x : 0, y = box ? box->y - m_host.scrollPosition() : 0, w = box ? box->width : 0, h = box ? box->height : 0;
        for (auto [name, v] : { std::pair { "x", x }, { "y", y }, { "width", w }, { "height", h }, { "top", y }, { "left", x }, { "right", x + w }, { "bottom", y + h } })
            rr.defineValue(o, name, Value::number(v), true);
        return Value::object(o);
    });
    r.method(ep, "getClientRects", 0, [](Realm& rr, const Value& t, std::span<const Value>, js::Object*) {
        Value rect = rr.call(rr.get(t, "getBoundingClientRect"), t);
        return Value::object(rr.newArray({ rect }));
    });
    r.method(ep, "scrollIntoView", 0, [this, selfElement](Realm& rr, const Value& t, std::span<const Value>, js::Object*) {
        if (auto box = m_host.elementBox(*selfElement(rr, t)))
            m_host.scrollTo(box->y);
        return Value::undefined();
    });
    r.method(ep, "insertAdjacentHTML", 2, [this, selfElement](Realm& rr, const Value& t, std::span<const Value> a, js::Object*) {
        dom::Element* e = selfElement(rr, t);
        std::string where = lowercase(rr.toString(arg(a, 0)));
        auto nodes = html::parseFragment(rr.toString(arg(a, 1)));
        dom::Node* parent = where == "afterbegin" || where == "beforeend" ? e : e->parent();
        if (!parent)
            return Value::undefined();
        dom::Node* reference = nullptr;
        if (where == "beforebegin")
            reference = e;
        else if (where == "afterbegin")
            reference = e->children().empty() ? nullptr : e->children().front().get();
        else if (where == "afterend") {
            size_t i = parent->indexOf(e);
            reference = i + 1 < parent->children().size() ? parent->children()[i + 1].get() : nullptr;
        }
        for (auto& n : nodes)
            parent->insertBefore(std::move(n), reference);
        changed();
        return Value::undefined();
    });
    r.method(ep, "insertAdjacentElement", 2, [this, selfElement](Realm& rr, const Value& t, std::span<const Value> a, js::Object*) {
        dom::Element* e = selfElement(rr, t);
        std::string where = lowercase(rr.toString(arg(a, 0)));
        dom::Node* n = unwrap(arg(a, 1));
        dom::Node* parent = where == "afterbegin" || where == "beforeend" ? e : e->parent();
        if (!parent || !n)
            return Value::null();
        dom::Node* reference = where == "beforebegin" ? e : where == "afterbegin" ? (e->children().empty() ? nullptr : e->children().front().get()) : nullptr;
        if (where == "afterend") {
            size_t i = parent->indexOf(e);
            reference = i + 1 < parent->children().size() ? parent->children()[i + 1].get() : nullptr;
        }
        insert(parent, n, reference);
        return arg(a, 1);
    });
    for (const char* name : { "focus", "blur", "scroll", "scrollTo", "scrollBy", "setPointerCapture", "releasePointerCapture", "requestFullscreen" })
        r.method(ep, name, 0, [](Realm&, const Value&, std::span<const Value>, js::Object*) { return Value::undefined(); });

    // --- Document ---
    js::Object* dp = documentPrototype;
    r.method(dp, "getElementById", 1, [this](Realm& rr, const Value&, std::span<const Value> a, js::Object*) {
        std::string id = rr.toString(arg(a, 0));
        std::function<dom::Element*(dom::Node&)> find = [&](dom::Node& n) -> dom::Element* {
            for (const auto& c : n.children()) {
                if (c->isElement()) {
                    const std::string* v = static_cast<dom::Element&>(*c).getAttribute("id");
                    if (v && *v == id)
                        return static_cast<dom::Element*>(c.get());
                }
                if (auto* f = find(*c))
                    return f;
            }
            return nullptr;
        };
        return wrap(find(m_document));
    });
    auto createElement = [this](Realm& rr, const Value&, std::span<const Value> a, js::Object*) {
        return wrap(m_document.keep(std::make_unique<dom::Element>(lowercase(rr.toString(arg(a, 0))))));
    };
    r.method(dp, "createElement", 1, createElement);
    r.method(dp, "createElementNS", 2, [this](Realm& rr, const Value&, std::span<const Value> a, js::Object*) {
        return wrap(m_document.keep(std::make_unique<dom::Element>(rr.toString(arg(a, 1)))));
    });
    r.method(dp, "createTextNode", 1, [this](Realm& rr, const Value&, std::span<const Value> a, js::Object*) {
        return wrap(m_document.keep(std::make_unique<dom::Text>(rr.toString(arg(a, 0)))));
    });
    r.method(dp, "createComment", 1, [this](Realm& rr, const Value&, std::span<const Value> a, js::Object*) {
        return wrap(m_document.keep(std::make_unique<dom::Comment>(rr.toString(arg(a, 0)))));
    });
    r.method(dp, "createDocumentFragment", 0, [this](Realm&, const Value&, std::span<const Value>, js::Object*) {
        return wrap(m_document.keep(std::make_unique<dom::Element>("#document-fragment")));
    });
    r.method(dp, "hasFocus", 0, [](Realm&, const Value&, std::span<const Value>, js::Object*) { return Value::boolean(true); });
    auto write = [this](Realm& rr, const Value&, std::span<const Value> a, js::Object*) {
        // Adds to the end of the body (Vireo runs scripts after parsing).
        std::string html;
        for (const Value& v : a)
            html += rr.toString(v);
        dom::Element* root = m_document.documentElement();
        dom::Node* body = nullptr;
        if (root) {
            for (const auto& c : root->children()) {
                if (c->isElement() && static_cast<dom::Element&>(*c).tagName() == "body")
                    body = c.get();
            }
        }
        if (body) {
            for (auto& n : html::parseFragment(html))
                body->insertBefore(std::move(n), nullptr);
            changed();
        }
        return Value::undefined();
    };
    r.method(dp, "write", 1, write);
    r.method(dp, "writeln", 1, write);
    for (const char* name : { "open", "close" })
        r.method(dp, name, 0, [](Realm&, const Value&, std::span<const Value>, js::Object*) { return Value::undefined(); });
    r.method(dp, "getSelection", 0, [](Realm& rr, const Value&, std::span<const Value>, js::Object*) {
        js::Object* s = rr.newObject();
        rr.method(s, "toString", 0, [](Realm&, const Value&, std::span<const Value>, js::Object*) { return Value::string(""); });
        rr.method(s, "removeAllRanges", 0, [](Realm&, const Value&, std::span<const Value>, js::Object*) { return Value::undefined(); });
        rr.defineValue(s, "rangeCount", Value::number(0), true);
        return Value::object(s);
    });
}

void DomBindings::installWindow()
{
    Realm& r = m_realm;
    js::Object* window = r.global;
    r.defineValue(window, "window", Value::object(window));
    r.defineValue(window, "self", Value::object(window));
    r.defineValue(window, "top", Value::object(window));
    r.defineValue(window, "parent", Value::object(window));
    r.defineValue(window, "frames", Value::object(window));
    r.defineValue(window, "document", wrap(&m_document));
    r.defineValue(window, "name", Value::string(""));
    r.defineValue(window, "closed", Value::boolean(false));
    r.defineValue(window, "opener", Value::null());
    r.defineValue(window, "isSecureContext", Value::boolean(m_host.documentUrl().scheme() == "https"));

    // --- location ---
    js::Object* location = r.newObject();
    r.defineValue(window, "location", Value::object(location));
    struct Part {
        const char* name;
        std::function<std::string(const net::URL&)> get;
    };
    for (const Part& part : {
             Part { "href", [](const net::URL& u) { return u.serialize(); } },
             Part { "protocol", [](const net::URL& u) { return u.scheme() + ":"; } },
             Part { "host", [](const net::URL& u) { return u.hostAndPort(); } },
             Part { "hostname", [](const net::URL& u) { return u.host(); } },
             Part { "port", [](const net::URL& u) {
                 std::string hp = u.hostAndPort();
                 size_t colon = hp.rfind(':');
                 return colon != std::string::npos && hp.find(']') == std::string::npos ? hp.substr(colon + 1) : std::string();
             } },
             Part { "pathname", [](const net::URL& u) { return u.path(); } },
             Part { "search", [](const net::URL& u) {
                 std::string pq = u.pathAndQuery();
                 size_t q = pq.find('?');
                 return q == std::string::npos || q + 1 == pq.size() ? std::string() : pq.substr(q);
             } },
             Part { "hash", [](const net::URL& u) { return u.fragment() && !u.fragment()->empty() ? "#" + *u.fragment() : std::string(); } },
             Part { "origin", [](const net::URL& u) { return u.scheme() + "://" + u.hostAndPort(); } } }) {
        auto getter = part.get;
        std::string name = part.name;
        r.defineAccessor(location, part.name,
            [this, getter](Realm&, const Value&, std::span<const Value>, js::Object*) { return Value::string(getter(m_host.documentUrl())); },
            [this, name](Realm& rr, const Value&, std::span<const Value> a, js::Object*) {
                std::string v = rr.toString(arg(a, 0));
                std::optional<net::URL> target;
                const net::URL& base = m_host.documentUrl();
                if (name == "href")
                    target = net::URL::parse(v, &base);
                else if (name == "hash")
                    target = net::URL::parse((v.starts_with("#") ? "" : "#") + v, &base);
                else if (name == "search")
                    target = net::URL::parse((v.starts_with("?") ? "" : "?") + v, &base);
                else if (name == "pathname")
                    target = net::URL::parse(v, &base);
                if (target)
                    m_host.navigate(*target, false);
                return Value::undefined();
            });
    }
    auto navigateTo = [this](bool replace) {
        return [this, replace](Realm& rr, const Value&, std::span<const Value> a, js::Object*) {
            if (auto target = net::URL::parse(rr.toString(arg(a, 0)), &m_host.documentUrl()))
                m_host.navigate(*target, replace);
            return Value::undefined();
        };
    };
    r.method(location, "assign", 1, navigateTo(false));
    r.method(location, "replace", 1, navigateTo(true));
    r.method(location, "reload", 0, [this](Realm&, const Value&, std::span<const Value>, js::Object*) {
        m_host.navigate(m_host.documentUrl(), true);
        return Value::undefined();
    });
    r.method(location, "toString", 0, [this](Realm&, const Value&, std::span<const Value>, js::Object*) {
        return Value::string(m_host.documentUrl().serialize());
    });

    // --- navigator, screen ---
    js::Object* navigator = r.newObject();
    r.defineValue(window, "navigator", Value::object(navigator));
    r.defineValue(navigator, "userAgent", Value::string("Mozilla/5.0 (X11; Linux x86_64) Vireo/0.1 Talon/0.1"), true);
    r.defineValue(navigator, "appName", Value::string("Netscape"), true);
    r.defineValue(navigator, "appVersion", Value::string("5.0 (X11)"), true);
    r.defineValue(navigator, "product", Value::string("Gecko"), true);
    r.defineValue(navigator, "vendor", Value::string(""), true);
    r.defineValue(navigator, "platform", Value::string("Linux x86_64"), true);
    r.defineValue(navigator, "language", Value::string("en-US"), true);
    r.defineValue(navigator, "languages", Value::object(r.newArray({ Value::string("en-US"), Value::string("en") })), true);
    r.defineValue(navigator, "onLine", Value::boolean(true), true);
    r.defineValue(navigator, "cookieEnabled", Value::boolean(true), true);
    r.defineValue(navigator, "webdriver", Value::boolean(false), true);
    r.defineValue(navigator, "hardwareConcurrency", Value::number(4), true);
    r.defineValue(navigator, "maxTouchPoints", Value::number(0), true);
    r.defineValue(navigator, "doNotTrack", Value::string("1"), true);
    r.method(navigator, "sendBeacon", 2, [](Realm&, const Value&, std::span<const Value>, js::Object*) { return Value::boolean(true); });
    js::Object* screen = r.newObject();
    r.defineValue(window, "screen", Value::object(screen));
    for (const char* name : { "width", "availWidth" })
        r.defineAccessor(screen, name, [this](Realm&, const Value&, std::span<const Value>, js::Object*) { return Value::number(m_host.viewportSize().width); });
    for (const char* name : { "height", "availHeight" })
        r.defineAccessor(screen, name, [this](Realm&, const Value&, std::span<const Value>, js::Object*) { return Value::number(m_host.viewportSize().height); });
    r.defineValue(screen, "colorDepth", Value::number(24), true);
    r.defineValue(screen, "pixelDepth", Value::number(24), true);

    // --- Viewport and scrolling ---
    for (const char* name : { "innerWidth", "outerWidth" })
        r.defineAccessor(window, name, [this](Realm&, const Value&, std::span<const Value>, js::Object*) { return Value::number(m_host.viewportSize().width); });
    for (const char* name : { "innerHeight", "outerHeight" })
        r.defineAccessor(window, name, [this](Realm&, const Value&, std::span<const Value>, js::Object*) { return Value::number(m_host.viewportSize().height); });
    for (const char* name : { "scrollY", "pageYOffset" })
        r.defineAccessor(window, name, [this](Realm&, const Value&, std::span<const Value>, js::Object*) { return Value::number(m_host.scrollPosition()); });
    for (const char* name : { "scrollX", "pageXOffset" })
        r.defineAccessor(window, name, [](Realm&, const Value&, std::span<const Value>, js::Object*) { return Value::number(0); });
    r.defineValue(window, "devicePixelRatio", Value::number(1), true);
    auto scrollTo = [this](bool relative) {
        return [this, relative](Realm& rr, const Value&, std::span<const Value> a, js::Object*) {
            double y = 0;
            if (arg(a, 0).isObject())
                y = rr.toNumber(rr.get(arg(a, 0), "top"));
            else
                y = rr.toNumber(arg(a, 1));
            if (std::isnan(y))
                return Value::undefined();
            m_host.scrollTo(static_cast<float>(relative ? m_host.scrollPosition() + y : y));
            return Value::undefined();
        };
    };
    r.method(window, "scrollTo", 2, scrollTo(false));
    r.method(window, "scroll", 2, scrollTo(false));
    r.method(window, "scrollBy", 2, scrollTo(true));

    // --- getComputedStyle, matchMedia ---
    js::Object* styleProto = r.newObject();
    r.method(styleProto, "getPropertyValue", 1, [](Realm& rr, const Value& t, std::span<const Value> a, js::Object*) {
        auto* view = t.isObject() ? dynamic_cast<ComputedStyleView*>(t.asObject()) : nullptr;
        return view ? Value::string(view->value(rr.toString(arg(a, 0)))) : Value::string("");
    });
    r.method(window, "getComputedStyle", 1, [this, styleProto](Realm& rr, const Value&, std::span<const Value> a, js::Object*) {
        dom::Element* e = unwrapElement(arg(a, 0));
        if (!e)
            rr.throwError(js::ErrorType::TypeError, "getComputedStyle: parameter 1 is not of type 'Element'");
        js::Object* view = rr.make<ComputedStyleView>(styleProto, e, m_host);
        view->internal = arg(a, 0);
        return Value::object(view);
    });
    r.method(window, "matchMedia", 1, [this](Realm& rr, const Value&, std::span<const Value> a, js::Object*) {
        std::string query = rr.toString(arg(a, 0));
        js::Object* list = rr.newObject();
        rr.defineValue(list, "media", Value::string(query), true);
        rr.defineValue(list, "matches", Value::boolean(css::mediaQueryMatches(query, static_cast<int>(m_host.viewportSize().width))), true);
        rr.defineValue(list, "onchange", Value::null(), true);
        for (const char* name : { "addListener", "removeListener", "addEventListener", "removeEventListener" })
            rr.method(list, name, 1, [](Realm&, const Value&, std::span<const Value>, js::Object*) { return Value::undefined(); });
        return Value::object(list);
    });

    // --- Storage ---
    js::Object* storageProto = r.newObject();
    auto storageSelf = [](Realm& rr, const Value& t) {
        auto* s = t.isObject() ? dynamic_cast<StorageObject*>(t.asObject()) : nullptr;
        if (!s)
            rr.throwError(js::ErrorType::TypeError, "Illegal invocation");
        return s;
    };
    r.method(storageProto, "getItem", 1, [storageSelf](Realm& rr, const Value& t, std::span<const Value> a, js::Object*) {
        auto* s = storageSelf(rr, t);
        auto it = s->items.find(rr.toString(arg(a, 0)));
        return it == s->items.end() ? Value::null() : Value::string(it->second);
    });
    r.method(storageProto, "setItem", 2, [storageSelf](Realm& rr, const Value& t, std::span<const Value> a, js::Object*) {
        storageSelf(rr, t)->items[rr.toString(arg(a, 0))] = rr.toString(arg(a, 1));
        return Value::undefined();
    });
    r.method(storageProto, "removeItem", 1, [storageSelf](Realm& rr, const Value& t, std::span<const Value> a, js::Object*) {
        storageSelf(rr, t)->items.erase(rr.toString(arg(a, 0)));
        return Value::undefined();
    });
    r.method(storageProto, "clear", 0, [storageSelf](Realm& rr, const Value& t, std::span<const Value>, js::Object*) {
        storageSelf(rr, t)->items.clear();
        return Value::undefined();
    });
    r.method(storageProto, "key", 1, [storageSelf](Realm& rr, const Value& t, std::span<const Value> a, js::Object*) {
        auto* s = storageSelf(rr, t);
        double i = rr.toIntegerOrInfinity(arg(a, 0));
        if (i < 0 || i >= static_cast<double>(s->items.size()))
            return Value::null();
        auto it = s->items.begin();
        std::advance(it, static_cast<long>(i));
        return Value::string(it->first);
    });
    r.defineValue(window, "localStorage", Value::object(r.make<StorageObject>(storageProto)));
    r.defineValue(window, "sessionStorage", Value::object(r.make<StorageObject>(storageProto)));

    // --- Dialogs, base64, performance, history, crypto ---
    r.method(window, "alert", 1, [](Realm& rr, const Value&, std::span<const Value> a, js::Object*) {
        if (rr.console)
            rr.console("info", "alert: " + rr.toString(arg(a, 0)));
        return Value::undefined();
    });
    r.method(window, "confirm", 1, [](Realm&, const Value&, std::span<const Value>, js::Object*) { return Value::boolean(false); });
    r.method(window, "prompt", 1, [](Realm&, const Value&, std::span<const Value>, js::Object*) { return Value::null(); });
    r.method(window, "print", 0, [](Realm&, const Value&, std::span<const Value>, js::Object*) { return Value::undefined(); });
    r.method(window, "open", 1, [](Realm&, const Value&, std::span<const Value>, js::Object*) { return Value::null(); });
    r.method(window, "btoa", 1, [](Realm& rr, const Value&, std::span<const Value> a, js::Object*) {
        std::string bytes;
        for (char16_t c : js::toUtf16(rr.toString(arg(a, 0)))) {
            if (c > 255)
                rr.throwError(js::ErrorType::Error, "InvalidCharacterError: The string to be encoded contains characters outside of the Latin1 range.");
            bytes += static_cast<char>(c);
        }
        return Value::string(base64Encode(bytes));
    });
    r.method(window, "atob", 1, [](Realm& rr, const Value&, std::span<const Value> a, js::Object*) {
        auto bytes = base64Decode(rr.toString(arg(a, 0)));
        if (!bytes)
            rr.throwError(js::ErrorType::Error, "InvalidCharacterError: The string to be decoded is not correctly encoded.");
        std::u16string units;
        for (char c : *bytes)
            units += static_cast<char16_t>(static_cast<unsigned char>(c));
        return Value::string(js::toUtf8(units));
    });
    js::Object* performance = r.newObject();
    r.defineValue(window, "performance", Value::object(performance));
    auto start = std::chrono::steady_clock::now();
    r.method(performance, "now", 0, [start](Realm&, const Value&, std::span<const Value>, js::Object*) {
        return Value::number(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
    });
    r.defineValue(performance, "timeOrigin", Value::number(static_cast<double>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count())), true);
    for (const char* name : { "mark", "measure", "clearMarks", "clearMeasures" })
        r.method(performance, name, 0, [](Realm&, const Value&, std::span<const Value>, js::Object*) { return Value::undefined(); });
    for (const char* name : { "getEntries", "getEntriesByType", "getEntriesByName" })
        r.method(performance, name, 0, [](Realm& rr, const Value&, std::span<const Value>, js::Object*) { return Value::object(rr.newArray()); });
    js::Object* history = r.newObject();
    r.defineValue(window, "history", Value::object(history));
    r.defineValue(history, "length", Value::number(1), true);
    r.defineValue(history, "state", Value::null(), true);
    r.defineValue(history, "scrollRestoration", Value::string("auto"), true);
    for (const char* name : { "pushState", "replaceState" }) {
        r.method(history, name, 3, [](Realm& rr, const Value& t, std::span<const Value> a, js::Object*) {
            rr.set(t, "state", arg(a, 0));
            return Value::undefined();
        });
    }
    for (const char* name : { "back", "forward", "go" })
        r.method(history, name, 0, [](Realm&, const Value&, std::span<const Value>, js::Object*) { return Value::undefined(); });
    js::Object* crypto = r.newObject();
    r.defineValue(window, "crypto", Value::object(crypto));
    auto rng = std::make_shared<std::mt19937_64>(std::random_device {}());
    r.method(crypto, "randomUUID", 0, [rng](Realm&, const Value&, std::span<const Value>, js::Object*) {
        static const char* hex = "0123456789abcdef";
        std::string out;
        for (int i = 0; i < 36; ++i) {
            if (i == 8 || i == 13 || i == 18 || i == 23)
                out += '-';
            else if (i == 14)
                out += '4';
            else if (i == 19)
                out += hex[8 + (*rng)() % 4];
            else
                out += hex[(*rng)() % 16];
        }
        return Value::string(out);
    });
    r.method(crypto, "getRandomValues", 1, [rng](Realm& rr, const Value&, std::span<const Value> a, js::Object*) {
        if (arg(a, 0).isObject()) {
            for (Value& v : arg(a, 0).asObject()->elements)
                v = Value::number(static_cast<double>((*rng)() % 256));
        }
        (void)rr;
        return arg(a, 0);
    });

    // --- Constructors that create elements ---
    js::builtins::defineConstructor(r, "Image", 2, elementPrototype, [this](Realm& rr, const Value&, std::span<const Value> a, js::Object*) {
        auto* e = static_cast<dom::Element*>(m_document.keep(std::make_unique<dom::Element>("img")));
        if (!arg(a, 0).isUndefined())
            e->setAttribute("width", rr.toString(arg(a, 0)));
        if (!arg(a, 1).isUndefined())
            e->setAttribute("height", rr.toString(arg(a, 1)));
        return wrap(e);
    });
    js::builtins::defineConstructor(r, "Option", 2, elementPrototype, [this](Realm& rr, const Value&, std::span<const Value> a, js::Object*) {
        auto* e = static_cast<dom::Element*>(m_document.keep(std::make_unique<dom::Element>("option")));
        if (!arg(a, 0).isUndefined())
            e->appendChild(std::make_unique<dom::Text>(rr.toString(arg(a, 0))));
        if (!arg(a, 1).isUndefined())
            e->setAttribute("value", rr.toString(arg(a, 1)));
        return wrap(e);
    });

    // --- Observers ---
    // IntersectionObserver reports everything as visible right away, so
    // lazy-loading code loads its images.
    js::Object* ioProto = r.newObject();
    js::builtins::defineConstructor(r, "IntersectionObserver", 1, ioProto, [ioProto](Realm& rr, const Value&, std::span<const Value> a, js::Object*) {
        js::Object* o = rr.make<js::Object>(js::Class::Object, ioProto);
        rr.defineValue(o, "\x01" "callback", arg(a, 0));
        return Value::object(o);
    });
    r.method(ioProto, "observe", 1, [](Realm& rr, const Value& t, std::span<const Value> a, js::Object*) {
        Value callback = rr.get(t, "\x01" "callback");
        Value target = arg(a, 0);
        if (!rr.isCallable(callback))
            return Value::undefined();
        Value observer = t;
        rr.enqueueMicrotask([&rr, callback, target, observer] {
            js::Object* entry = rr.newObject();
            rr.defineValue(entry, "target", target, true);
            rr.defineValue(entry, "isIntersecting", Value::boolean(true), true);
            rr.defineValue(entry, "intersectionRatio", Value::number(1), true);
            Value rect = rr.call(rr.get(target, "getBoundingClientRect"), target);
            rr.defineValue(entry, "boundingClientRect", rect, true);
            rr.defineValue(entry, "intersectionRect", rect, true);
            Value args[] = { Value::object(rr.newArray({ Value::object(entry) })), observer };
            rr.call(callback, observer, args);
        }, { callback, target, observer });
        return Value::undefined();
    });
    for (const char* name : { "unobserve", "disconnect" })
        r.method(ioProto, name, 0, [](Realm&, const Value&, std::span<const Value>, js::Object*) { return Value::undefined(); });
    r.method(ioProto, "takeRecords", 0, [](Realm& rr, const Value&, std::span<const Value>, js::Object*) { return Value::object(rr.newArray()); });
    for (const char* name : { "MutationObserver", "ResizeObserver", "PerformanceObserver" }) {
        js::Object* proto = r.newObject();
        js::builtins::defineConstructor(r, name, 1, proto, [proto](Realm& rr, const Value&, std::span<const Value>, js::Object*) {
            return Value::object(rr.make<js::Object>(js::Class::Object, proto));
        });
        for (const char* m : { "observe", "unobserve", "disconnect" })
            r.method(proto, m, 0, [](Realm&, const Value&, std::span<const Value>, js::Object*) { return Value::undefined(); });
        r.method(proto, "takeRecords", 0, [](Realm& rr, const Value&, std::span<const Value>, js::Object*) { return Value::object(rr.newArray()); });
    }
    js::Object* cssObject = r.newObject();
    r.defineValue(window, "CSS", Value::object(cssObject));
    r.method(cssObject, "supports", 2, [](Realm&, const Value&, std::span<const Value>, js::Object*) { return Value::boolean(false); });
    r.method(cssObject, "escape", 1, [](Realm& rr, const Value&, std::span<const Value> a, js::Object*) {
        std::string out;
        for (char c : rr.toString(arg(a, 0))) {
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || static_cast<unsigned char>(c) >= 0x80))
                out += '\\';
            out += c;
        }
        return Value::string(out);
    });
}

} // namespace talon::script
