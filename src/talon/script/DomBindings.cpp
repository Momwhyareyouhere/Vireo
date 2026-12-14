// The native half of the DOM: operations on node handles that the
// JavaScript half (DomScript.cpp) builds the DOM classes from.

#include "talon/script/DomBindings.h"

#include <algorithm>
#include <chrono>
#include <functional>

#include <quickjs.h>

#include "talon/css/Stylesheet.h"
#include "talon/html/Parser.h"

namespace talon::script {

extern const char* kDomScript;

namespace {

DomBindings& bindings(JSContext* ctx) { return *static_cast<DomBindings*>(static_cast<Engine*>(JS_GetContextOpaque(ctx))->bindings); }

std::string str(JSContext* ctx, JSValueConst v)
{
    size_t length = 0;
    const char* s = JS_ToCStringLen(ctx, &length, v);
    std::string out = s ? std::string(s, length) : std::string();
    JS_FreeCString(ctx, s);
    return out;
}

double num(JSContext* ctx, JSValueConst v)
{
    double d = 0;
    JS_ToFloat64(ctx, &d, v);
    return d;
}

JSValue make(JSContext* ctx, const std::string& s) { return JS_NewStringLen(ctx, s.data(), s.size()); }

JSValueConst arg(int argc, JSValueConst* argv, int i) { return i < argc ? argv[i] : JS_UNDEFINED; }

dom::Node* nodeArg(JSContext* ctx, int argc, JSValueConst* argv, int i) { return bindings(ctx).node(num(ctx, arg(argc, argv, i))); }

dom::Element* elementArg(JSContext* ctx, int argc, JSValueConst* argv, int i)
{
    dom::Node* n = nodeArg(ctx, argc, argv, i);
    return n && n->isElement() ? static_cast<dom::Element*>(n) : nullptr;
}

// Throws a DOMException with a name (HierarchyRequestError, SyntaxError...).
JSValue throwDom(JSContext* ctx, const std::string& message, const char* name)
{
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue ctor = JS_GetPropertyStr(ctx, global, "DOMException");
    JSValue args[] = { make(ctx, message), JS_NewString(ctx, name) };
    JSValue error = JS_CallConstructor(ctx, ctor, 2, args);
    JS_FreeValue(ctx, args[0]);
    JS_FreeValue(ctx, args[1]);
    JS_FreeValue(ctx, ctor);
    JS_FreeValue(ctx, global);
    return JS_Throw(ctx, error);
}

JSValue handles(JSContext* ctx, const std::vector<dom::Node*>& nodes)
{
    JSValue array = JS_NewArray(ctx);
    for (uint32_t i = 0; i < nodes.size(); ++i)
        JS_SetPropertyUint32(ctx, array, i, JS_NewFloat64(ctx, bindings(ctx).handle(nodes[i])));
    return array;
}

JSValue handleValue(JSContext* ctx, const dom::Node* n) { return JS_NewFloat64(ctx, bindings(ctx).handle(n)); }

std::string lowercase(std::string_view s)
{
    std::string out(s);
    for (char& c : out)
        c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    return out;
}

bool isVoid(std::string_view tag)
{
    static const char* tags[] = { "area", "base", "br", "col", "embed", "hr", "img", "input", "link", "meta", "source", "track", "wbr" };
    return std::find(std::begin(tags), std::end(tags), tag) != std::end(tags);
}

std::string escape(std::string_view s, bool attribute)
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

std::string serialize(const dom::Node& node)
{
    std::string out;
    auto children = [&] {
        for (const auto& c : node.children())
            out += serialize(*c);
    };
    switch (node.type()) {
    case dom::NodeType::Text: {
        const auto* parent = node.parent() && node.parent()->isElement() ? static_cast<const dom::Element*>(node.parent()) : nullptr;
        bool raw = parent && (parent->tagName() == "script" || parent->tagName() == "style");
        const std::string& data = static_cast<const dom::Text&>(node).data();
        return raw ? data : escape(data, false);
    }
    case dom::NodeType::Comment:
        return "<!--" + static_cast<const dom::Comment&>(node).data() + "-->";
    case dom::NodeType::DocumentType:
        return "<!DOCTYPE " + static_cast<const dom::DocumentType&>(node).name() + ">";
    case dom::NodeType::Document:
        children();
        return out;
    case dom::NodeType::Element:
        break;
    }
    const auto& e = static_cast<const dom::Element&>(node);
    if (e.tagName() == "#document-fragment") {
        children();
        return out;
    }
    out = "<" + e.tagName();
    for (const auto& a : e.attributes())
        out += " " + a.name + "=\"" + escape(a.value, true) + "\"";
    out += ">";
    if (isVoid(e.tagName()))
        return out;
    children();
    return out + "</" + e.tagName() + ">";
}

std::string textOf(const dom::Node& node)
{
    if (node.isText())
        return static_cast<const dom::Text&>(node).data();
    if (node.type() == dom::NodeType::Comment)
        return static_cast<const dom::Comment&>(node).data();
    std::string out;
    for (const auto& c : node.children()) {
        if (c->type() != dom::NodeType::Comment)
            out += textOf(*c);
    }
    return out;
}

std::unique_ptr<dom::Node> cloneTree(const dom::Node& src, bool deep)
{
    std::unique_ptr<dom::Node> copy;
    switch (src.type()) {
    case dom::NodeType::Element: {
        const auto& e = static_cast<const dom::Element&>(src);
        copy = std::make_unique<dom::Element>(e.tagName(), e.attributes());
        break;
    }
    case dom::NodeType::Text: copy = std::make_unique<dom::Text>(static_cast<const dom::Text&>(src).data()); break;
    case dom::NodeType::Comment: copy = std::make_unique<dom::Comment>(static_cast<const dom::Comment&>(src).data()); break;
    case dom::NodeType::DocumentType: copy = std::make_unique<dom::DocumentType>(static_cast<const dom::DocumentType&>(src).name()); break;
    case dom::NodeType::Document: copy = std::make_unique<dom::Element>("#document-fragment"); break;
    }
    if (deep) {
        for (const auto& c : src.children())
            copy->insertBefore(cloneTree(*c, true), nullptr);
    }
    return copy;
}

// Elements under `root` matching a selector list, in document order.
std::optional<std::vector<dom::Node*>> select(dom::Node* root, const std::string& selectors, bool firstOnly)
{
    std::vector<css::Selector> parsed;
    int depth = 0;
    size_t start = 0;
    for (size_t i = 0; i <= selectors.size(); ++i) {
        char c = i < selectors.size() ? selectors[i] : ',';
        if (c == '(' || c == '[')
            ++depth;
        else if (c == ')' || c == ']')
            --depth;
        else if (c == ',' && depth == 0) {
            auto s = css::parseSelector(selectors.substr(start, i - start));
            if (!s)
                return std::nullopt;
            parsed.push_back(std::move(*s));
            start = i + 1;
        }
    }
    std::vector<dom::Node*> out;
    std::function<bool(dom::Node&)> walk = [&](dom::Node& n) {
        for (const auto& c : n.children()) {
            if (c->isElement()) {
                const auto& e = static_cast<const dom::Element&>(*c);
                if (std::any_of(parsed.begin(), parsed.end(), [&](const css::Selector& s) { return css::matches(s, e); })) {
                    out.push_back(c.get());
                    if (firstOnly)
                        return true;
                }
            }
            if (walk(*c))
                return true;
        }
        return false;
    };
    walk(*root);
    return out;
}

// --- The natives ---

#define NATIVE(name) JSValue name(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv)

NATIVE(nNodeType)
{
    dom::Node* n = nodeArg(ctx, argc, argv, 0);
    static const int types[] = { 9, 10, 1, 3, 8 };
    if (!n)
        return JS_NewInt32(ctx, 0);
    if (n->isElement() && static_cast<dom::Element*>(n)->tagName() == "#document-fragment")
        return JS_NewInt32(ctx, 11);
    return JS_NewInt32(ctx, types[static_cast<int>(n->type())]);
}

NATIVE(nTag)
{
    dom::Node* n = nodeArg(ctx, argc, argv, 0);
    if (n && n->isElement())
        return make(ctx, static_cast<dom::Element*>(n)->tagName());
    if (n && n->type() == dom::NodeType::DocumentType)
        return make(ctx, static_cast<dom::DocumentType*>(n)->name());
    return JS_NewString(ctx, "");
}

NATIVE(nParent)
{
    dom::Node* n = nodeArg(ctx, argc, argv, 0);
    return handleValue(ctx, n ? n->parent() : nullptr);
}

NATIVE(nChildren)
{
    dom::Node* n = nodeArg(ctx, argc, argv, 0);
    std::vector<dom::Node*> kids;
    if (n) {
        bool elementsOnly = JS_ToBool(ctx, arg(argc, argv, 1));
        for (const auto& c : n->children()) {
            if (!elementsOnly || c->isElement())
                kids.push_back(c.get());
        }
    }
    return handles(ctx, kids);
}

NATIVE(nSibling)
{
    dom::Node* n = nodeArg(ctx, argc, argv, 0);
    int direction = static_cast<int>(num(ctx, arg(argc, argv, 1)));
    bool elementsOnly = JS_ToBool(ctx, arg(argc, argv, 2));
    if (!n || !n->parent())
        return JS_NewFloat64(ctx, 0);
    const auto& kids = n->parent()->children();
    long i = static_cast<long>(n->parent()->indexOf(n));
    for (long j = i + direction; j >= 0 && j < static_cast<long>(kids.size()); j += direction) {
        dom::Node* s = kids[static_cast<size_t>(j)].get();
        if (!elementsOnly || s->isElement())
            return handleValue(ctx, s);
    }
    return JS_NewFloat64(ctx, 0);
}

NATIVE(nText)
{
    dom::Node* n = nodeArg(ctx, argc, argv, 0);
    return make(ctx, n ? textOf(*n) : "");
}

NATIVE(nSetText)
{
    dom::Node* n = nodeArg(ctx, argc, argv, 0);
    std::string text = str(ctx, arg(argc, argv, 1));
    DomBindings& b = bindings(ctx);
    if (!n)
        return JS_UNDEFINED;
    if (n->isText()) {
        static_cast<dom::Text*>(n)->setData(text);
    } else if (n->type() == dom::NodeType::Comment) {
        static_cast<dom::Comment*>(n)->setData(text);
    } else {
        while (!n->children().empty())
            b.document().keep(n->removeChild(n->children().front().get()));
        if (!text.empty())
            n->appendChild(std::make_unique<dom::Text>(text));
    }
    b.changed();
    return JS_UNDEFINED;
}

NATIVE(nGetAttr)
{
    dom::Element* e = elementArg(ctx, argc, argv, 0);
    const std::string* v = e ? e->getAttribute(lowercase(str(ctx, arg(argc, argv, 1)))) : nullptr;
    return v ? make(ctx, *v) : JS_NULL;
}

NATIVE(nSetAttr)
{
    if (dom::Element* e = elementArg(ctx, argc, argv, 0)) {
        e->setAttribute(lowercase(str(ctx, arg(argc, argv, 1))), str(ctx, arg(argc, argv, 2)));
        bindings(ctx).changed();
    }
    return JS_UNDEFINED;
}

NATIVE(nRemoveAttr)
{
    if (dom::Element* e = elementArg(ctx, argc, argv, 0)) {
        e->removeAttribute(lowercase(str(ctx, arg(argc, argv, 1))));
        bindings(ctx).changed();
    }
    return JS_UNDEFINED;
}

NATIVE(nAttrNames)
{
    JSValue array = JS_NewArray(ctx);
    if (dom::Element* e = elementArg(ctx, argc, argv, 0)) {
        uint32_t i = 0;
        for (const auto& a : e->attributes())
            JS_SetPropertyUint32(ctx, array, i++, make(ctx, a.name));
    }
    return array;
}

NATIVE(nInsert)
{
    DomBindings& b = bindings(ctx);
    dom::Node* parent = nodeArg(ctx, argc, argv, 0);
    dom::Node* child = nodeArg(ctx, argc, argv, 1);
    dom::Node* before = nodeArg(ctx, argc, argv, 2);
    if (!parent || !child)
        return JS_ThrowTypeError(ctx, "parameter is not of type 'Node'");
    for (dom::Node* a = parent; a; a = a->parent()) {
        if (a == child)
            return throwDom(ctx, "The new child element contains the parent.", "HierarchyRequestError");
    }
    if (before && before->parent() != parent)
        return throwDom(ctx, "The node before which the new node is to be inserted is not a child of this node.", "NotFoundError");
    if (child == before)
        return JS_UNDEFINED;
    std::vector<dom::Node*> added;
    if (child->isElement() && static_cast<dom::Element*>(child)->tagName() == "#document-fragment") {
        while (!child->children().empty()) {
            added.push_back(child->children().front().get());
            parent->insertBefore(child->removeChild(child->children().front().get()), before);
        }
    } else if (auto owned = b.document().take(child)) {
        added.push_back(owned.get());
        parent->insertBefore(std::move(owned), before);
    }
    b.changed();
    // Scripts now in the document run (inline ones right here).
    bool connected = false;
    for (dom::Node* a = parent; a; a = a->parent())
        connected = connected || a == &b.document();
    if (connected) {
        for (dom::Node* n : added)
            b.inserted(*n);
    }
    return JS_UNDEFINED;
}

NATIVE(nRemove)
{
    DomBindings& b = bindings(ctx);
    dom::Node* n = nodeArg(ctx, argc, argv, 0);
    if (n && n->parent()) {
        b.document().keep(n->parent()->removeChild(n));
        b.changed();
    }
    return JS_UNDEFINED;
}

NATIVE(nCreate)
{
    DomBindings& b = bindings(ctx);
    std::string kind = str(ctx, arg(argc, argv, 0)), value = str(ctx, arg(argc, argv, 1));
    std::unique_ptr<dom::Node> n;
    if (kind == "element")
        n = std::make_unique<dom::Element>(value);
    else if (kind == "text")
        n = std::make_unique<dom::Text>(value);
    else if (kind == "comment")
        n = std::make_unique<dom::Comment>(value);
    else
        n = std::make_unique<dom::Element>("#document-fragment");
    return handleValue(ctx, b.document().keep(std::move(n)));
}

NATIVE(nClone)
{
    dom::Node* n = nodeArg(ctx, argc, argv, 0);
    if (!n)
        return JS_NewFloat64(ctx, 0);
    return handleValue(ctx, bindings(ctx).document().keep(cloneTree(*n, JS_ToBool(ctx, arg(argc, argv, 1)))));
}

NATIVE(nHtml)
{
    dom::Node* n = nodeArg(ctx, argc, argv, 0);
    if (!n)
        return JS_NewString(ctx, "");
    if (JS_ToBool(ctx, arg(argc, argv, 1)))
        return make(ctx, serialize(*n));
    std::string out;
    for (const auto& c : n->children())
        out += serialize(*c);
    return make(ctx, out);
}

// where: "inner" (replace children), "outer" (replace the node),
// beforebegin / afterbegin / beforeend / afterend
NATIVE(nSetHtml)
{
    DomBindings& b = bindings(ctx);
    dom::Node* n = nodeArg(ctx, argc, argv, 0);
    std::string where = lowercase(str(ctx, arg(argc, argv, 1))), html = str(ctx, arg(argc, argv, 2));
    if (!n)
        return JS_UNDEFINED;
    if (where == "inner") {
        while (!n->children().empty())
            b.document().keep(n->removeChild(n->children().front().get()));
        if (n->isElement() && (static_cast<dom::Element*>(n)->tagName() == "script" || static_cast<dom::Element*>(n)->tagName() == "style")) {
            n->appendChild(std::make_unique<dom::Text>(html));
            b.changed();
            return JS_UNDEFINED;
        }
    }
    dom::Node* parent = where == "inner" || where == "afterbegin" || where == "beforeend" ? n : n->parent();
    if (!parent)
        return JS_UNDEFINED;
    dom::Node* reference = nullptr;
    if (where == "beforebegin" || where == "outer")
        reference = n;
    else if (where == "afterbegin")
        reference = n->children().empty() ? nullptr : n->children().front().get();
    else if (where == "afterend") {
        size_t i = parent->indexOf(n);
        reference = i + 1 < parent->children().size() ? parent->children()[i + 1].get() : nullptr;
    }
    for (auto& node : html::parseFragment(html)) {
        // Scripts from innerHTML never run.
        auto mark = [&](auto& self, const dom::Node& n) -> void {
            if (n.isElement() && static_cast<const dom::Element&>(n).tagName() == "script")
                b.startedScripts.insert(&n);
            for (const auto& c : n.children())
                self(self, *c);
        };
        mark(mark, *node);
        parent->insertBefore(std::move(node), reference);
    }
    if (where == "outer")
        b.document().keep(parent->removeChild(n));
    b.changed();
    return JS_UNDEFINED;
}

NATIVE(nQuery)
{
    dom::Node* root = nodeArg(ctx, argc, argv, 0);
    std::string selectors = str(ctx, arg(argc, argv, 1));
    if (!root)
        return JS_NewArray(ctx);
    auto found = select(root, selectors, JS_ToBool(ctx, arg(argc, argv, 2)));
    if (!found)
        return throwDom(ctx, "'" + selectors + "' is not a valid selector", "SyntaxError");
    return handles(ctx, *found);
}

NATIVE(nById)
{
    dom::Node* root = nodeArg(ctx, argc, argv, 0);
    std::string id = str(ctx, arg(argc, argv, 1));
    std::function<dom::Node*(dom::Node&)> find = [&](dom::Node& n) -> dom::Node* {
        for (const auto& c : n.children()) {
            if (c->isElement()) {
                const std::string* v = static_cast<const dom::Element&>(*c).getAttribute("id");
                if (v && *v == id)
                    return c.get();
            }
            if (dom::Node* f = find(*c))
                return f;
        }
        return nullptr;
    };
    return handleValue(ctx, root ? find(*root) : nullptr);
}

NATIVE(nMatches)
{
    dom::Element* e = elementArg(ctx, argc, argv, 0);
    std::string selectors = str(ctx, arg(argc, argv, 1));
    if (!e)
        return JS_FALSE;
    dom::Node* root = e;
    while (root->parent())
        root = root->parent();
    auto found = select(root, selectors, false);
    if (!found)
        return throwDom(ctx, "'" + selectors + "' is not a valid selector", "SyntaxError");
    return JS_NewBool(ctx, std::find(found->begin(), found->end(), e) != found->end());
}

NATIVE(nBox)
{
    dom::Element* e = elementArg(ctx, argc, argv, 0);
    auto box = e ? bindings(ctx).host().elementBox(*e) : std::nullopt;
    if (!box)
        return JS_NULL;
    JSValue a = JS_NewArray(ctx);
    float v[] = { box->x, box->y, box->width, box->height };
    for (uint32_t i = 0; i < 4; ++i)
        JS_SetPropertyUint32(ctx, a, i, JS_NewFloat64(ctx, v[i]));
    return a;
}

NATIVE(nComputed)
{
    dom::Element* e = elementArg(ctx, argc, argv, 0);
    const css::ComputedStyle* style = e ? bindings(ctx).host().computedStyle(*e) : nullptr;
    const std::string* v = style ? style->get(str(ctx, arg(argc, argv, 1))) : nullptr;
    return v ? make(ctx, *v) : JS_NULL;
}

NATIVE(nControl)
{
    dom::Element* e = elementArg(ctx, argc, argv, 0);
    if (!e)
        return JS_UNDEFINED;
    ScriptHost& host = bindings(ctx).host();
    std::string what = str(ctx, arg(argc, argv, 1));
    if (argc < 3) { // get
        if (what == "checked")
            return JS_NewBool(ctx, host.controlChecked(*e));
        return make(ctx, host.controlValue(*e));
    }
    if (what == "checked")
        host.setControlChecked(*e, JS_ToBool(ctx, argv[2]));
    else
        host.setControlValue(*e, str(ctx, argv[2]));
    bindings(ctx).changed();
    return JS_UNDEFINED;
}

NATIVE(nResolve)
{
    const net::URL& base = bindings(ctx).host().documentUrl();
    std::string rel = str(ctx, arg(argc, argv, 0));
    std::optional<net::URL> baseOverride;
    if (argc > 1 && !JS_IsUndefined(argv[1]))
        baseOverride = net::URL::parse(str(ctx, argv[1]), &base);
    auto url = net::URL::parse(rel, baseOverride ? &*baseOverride : &base);
    return url ? make(ctx, url->serialize()) : JS_NULL;
}

// The parts of an absolute URL: [protocol, host, hostname, port, pathname, search, hash]
NATIVE(nUrlParts)
{
    auto url = net::URL::parse(str(ctx, arg(argc, argv, 0)));
    if (!url)
        return JS_NULL;
    std::string hp = url->hostAndPort(), port;
    size_t colon = hp.rfind(':');
    if (colon != std::string::npos && hp.find(']') == std::string::npos)
        port = hp.substr(colon + 1);
    std::string pq = url->pathAndQuery();
    size_t q = pq.find('?');
    std::string search = q == std::string::npos || q + 1 == pq.size() ? "" : pq.substr(q);
    std::string hash = url->fragment() && !url->fragment()->empty() ? "#" + *url->fragment() : "";
    std::string parts[] = { url->scheme() + ":", hp, url->host(), port, url->path(), search, hash };
    JSValue a = JS_NewArray(ctx);
    for (uint32_t i = 0; i < 7; ++i)
        JS_SetPropertyUint32(ctx, a, i, make(ctx, parts[i]));
    return a;
}

NATIVE(nPage)
{
    ScriptHost& host = bindings(ctx).host();
    std::string what = str(ctx, arg(argc, argv, 0));
    if (what == "url")
        return make(ctx, host.documentUrl().serialize());
    if (what == "cookie")
        return make(ctx, host.cookies());
    if (what == "setCookie") {
        host.setCookie(str(ctx, arg(argc, argv, 1)));
        return JS_UNDEFINED;
    }
    if (what == "navigate" || what == "replace") {
        if (auto url = net::URL::parse(str(ctx, arg(argc, argv, 1)), &host.documentUrl()))
            host.navigate(*url, what == "replace");
        return JS_UNDEFINED;
    }
    if (what == "width")
        return JS_NewFloat64(ctx, host.viewportSize().width);
    if (what == "height")
        return JS_NewFloat64(ctx, host.viewportSize().height);
    if (what == "scrollY")
        return JS_NewFloat64(ctx, host.scrollPosition());
    if (what == "scrollTo") {
        host.scrollTo(static_cast<float>(num(ctx, arg(argc, argv, 1))));
        return JS_UNDEFINED;
    }
    if (what == "media")
        return JS_NewBool(ctx, css::mediaQueryMatches(str(ctx, arg(argc, argv, 1)), static_cast<int>(host.viewportSize().width)));
    if (what == "now")
        return JS_NewFloat64(ctx, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count());
    if (what == "document")
        return handleValue(ctx, &bindings(ctx).document());
    if (what == "storage")
        return make(ctx, host.loadStorage());
    if (what == "saveStorage") {
        host.saveStorage(str(ctx, arg(argc, argv, 1)));
        return JS_UNDEFINED;
    }
    return JS_UNDEFINED;
}

// fetch(id, method, url, [[name, value]...], body, credentials)
NATIVE(nFetch)
{
    FetchRequest request;
    double id = num(ctx, arg(argc, argv, 0));
    request.method = str(ctx, arg(argc, argv, 1));
    request.url = str(ctx, arg(argc, argv, 2));
    JSValueConst headers = arg(argc, argv, 3);
    if (JS_IsArray(headers)) {
        int64_t length = 0;
        JS_GetLength(ctx, headers, &length);
        for (int64_t i = 0; i < length; ++i) {
            JSValue pair = JS_GetPropertyInt64(ctx, headers, i);
            JSValue name = JS_GetPropertyUint32(ctx, pair, 0), value = JS_GetPropertyUint32(ctx, pair, 1);
            request.headers.push_back({ str(ctx, name), str(ctx, value) });
            JS_FreeValue(ctx, name);
            JS_FreeValue(ctx, value);
            JS_FreeValue(ctx, pair);
        }
    }
    if (!JS_IsUndefined(arg(argc, argv, 4)) && !JS_IsNull(arg(argc, argv, 4)))
        request.body = str(ctx, argv[4]);
    if (argc > 5)
        request.credentials = str(ctx, argv[5]);
    bindings(ctx).host().fetch(id, request);
    return JS_UNDEFINED;
}

#undef NATIVE

} // namespace

DomBindings::DomBindings(Engine& engine, dom::Document& document, ScriptHost& host) : m_engine(engine), m_document(document), m_host(host)
{
    m_engine.bindings = this;
    JSContext* ctx = m_engine.context();
    JSValue native = JS_NewObject(ctx);
    struct Entry {
        const char* name;
        JSCFunction* fn;
        int length;
    };
    for (const Entry& e : { Entry { "nodeType", nNodeType, 1 }, Entry { "tag", nTag, 1 }, Entry { "parent", nParent, 1 }, Entry { "children", nChildren, 2 },
                            Entry { "sibling", nSibling, 3 }, Entry { "text", nText, 1 }, Entry { "setText", nSetText, 2 }, Entry { "getAttr", nGetAttr, 2 },
                            Entry { "setAttr", nSetAttr, 3 }, Entry { "removeAttr", nRemoveAttr, 2 }, Entry { "attrNames", nAttrNames, 1 },
                            Entry { "insert", nInsert, 3 }, Entry { "remove", nRemove, 1 }, Entry { "create", nCreate, 2 }, Entry { "clone", nClone, 2 },
                            Entry { "html", nHtml, 2 }, Entry { "setHtml", nSetHtml, 3 }, Entry { "query", nQuery, 3 }, Entry { "byId", nById, 2 }, Entry { "matches", nMatches, 2 },
                            Entry { "box", nBox, 1 }, Entry { "computed", nComputed, 2 }, Entry { "control", nControl, 3 }, Entry { "resolve", nResolve, 2 },
                            Entry { "urlParts", nUrlParts, 1 }, Entry { "page", nPage, 2 }, Entry { "fetch", nFetch, 6 } })
        JS_SetPropertyStr(ctx, native, e.name, JS_NewCFunction(ctx, e.fn, e.name, e.length));
    JSValue global = JS_GetGlobalObject(ctx);
    JS_SetPropertyStr(ctx, global, "__native", native);
    JS_FreeValue(ctx, global);
    m_engine.beginTask();
    JSValue r = JS_Eval(ctx, kDomScript, std::char_traits<char>::length(kDomScript), "<dom>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(r) && m_engine.console)
        m_engine.console("error", "DOM setup failed: " + m_engine.takeException());
    JS_FreeValue(ctx, r);
}

double DomBindings::handle(const dom::Node* node)
{
    if (!node)
        return 0;
    if (auto it = m_handles.find(node); it != m_handles.end())
        return it->second;
    auto h = static_cast<double>(m_nodes.size());
    m_nodes.push_back(const_cast<dom::Node*>(node));
    m_handles[node] = h;
    return h;
}

dom::Node* DomBindings::node(double handle) const
{
    auto i = static_cast<size_t>(handle);
    return handle >= 0 && i < m_nodes.size() ? m_nodes[i] : nullptr;
}

double DomBindings::callHook(const char* name, const std::string& argument, double number)
{
    JSContext* ctx = m_engine.context();
    JS_UpdateStackTop(m_engine.runtime());
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue hooks = JS_GetPropertyStr(ctx, global, "__vireo");
    JSValue fn = JS_GetPropertyStr(ctx, hooks, name);
    double out = 0;
    if (JS_IsFunction(ctx, fn)) {
        JSValue args[] = { JS_NewFloat64(ctx, number), make(ctx, argument) };
        JSValue r = JS_Call(ctx, fn, hooks, 2, args);
        JS_FreeValue(ctx, args[1]);
        if (JS_IsException(r)) {
            if (m_engine.console)
                m_engine.console("error", m_engine.takeException());
        } else {
            JS_ToFloat64(ctx, &out, r);
        }
        JS_FreeValue(ctx, r);
    }
    JS_FreeValue(ctx, fn);
    JS_FreeValue(ctx, hooks);
    JS_FreeValue(ctx, global);
    m_engine.runJobs();
    return out;
}

void DomBindings::setCurrentScript(const dom::Node* script)
{
    callHook("setCurrentScript", {}, script ? handle(script) : 0);
}

void DomBindings::inserted(dom::Node& node)
{
    std::vector<dom::Element*> scripts;
    auto walk = [&](auto& self, dom::Node& n) -> void {
        if (n.isElement() && static_cast<dom::Element&>(n).tagName() == "script") {
            if (!startedScripts.contains(&n))
                scripts.push_back(static_cast<dom::Element*>(&n));
            return;
        }
        for (const auto& c : n.children())
            self(self, *c);
    };
    walk(walk, node);
    for (dom::Element* script : scripts) // (running one may change the tree)
        m_host.scriptInserted(*script);
}

bool DomBindings::dispatch(const dom::Node* target, const std::string& type, bool bubbles)
{
    m_engine.beginTask();
    return callHook(bubbles ? "dispatch" : "dispatchOnly", type, handle(target)) != 0;
}

void DomBindings::setReadyState(const std::string& state) { callHook("readyState", state); }

void DomBindings::fetchDone(double id, const std::string& result)
{
    m_engine.beginTask();
    callHook("fetchDone", result, id);
}

int DomBindings::runTimers()
{
    m_engine.beginTask();
    return static_cast<int>(callHook("runTimers"));
}

std::optional<double> DomBindings::nextTimer()
{
    double delay = callHook("nextTimer");
    if (delay < 0)
        return std::nullopt;
    return delay;
}

} // namespace talon::script
