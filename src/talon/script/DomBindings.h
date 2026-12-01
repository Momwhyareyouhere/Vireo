#pragma once

#include <memory>
#include <optional>
#include <string>
#include <unordered_map>

#include "talon/css/StyleResolver.h"
#include "talon/dom/Node.h"
#include "talon/js/Realm.h"
#include "talon/layout/Layout.h"
#include "talon/net/URL.h"

// The DOM as JavaScript sees it: document, elements, window.
namespace talon::script {

// What the bindings need from the page around them.
class ScriptHost {
public:
    virtual ~ScriptHost() = default;
    virtual const net::URL& documentUrl() const = 0;
    // Layout answers (these may lay the page out first).
    virtual std::optional<layout::Rect> elementBox(const dom::Element& element) = 0;
    virtual const css::ComputedStyle* computedStyle(const dom::Element& element) = 0;
    virtual layout::Viewport viewportSize() const = 0;
    virtual float scrollPosition() const = 0;
    virtual void scrollTo(float y) = 0;
    // Form controls keep their state in the page, not the DOM.
    virtual std::string controlValue(const dom::Element& element) = 0;
    virtual void setControlValue(const dom::Element& element, const std::string& value) = 0;
    virtual bool controlChecked(const dom::Element& element) = 0;
    virtual void setControlChecked(const dom::Element& element, bool checked) = 0;
    virtual std::string cookies() = 0;
    virtual void setCookie(const std::string& cookie) = 0;
    // location.href = ..., location.reload()...
    virtual void navigate(const net::URL& url, bool replace) = 0;
};

class DomBindings {
public:
    DomBindings(js::Realm& realm, dom::Document& document, ScriptHost& host);
    ~DomBindings();
    DomBindings(const DomBindings&) = delete;
    DomBindings& operator=(const DomBindings&) = delete;

    // The (one) wrapper of a node; null for nullptr.
    js::Value wrap(dom::Node* node);
    dom::Node* unwrap(const js::Value& v) const;
    dom::Element* unwrapElement(const js::Value& v) const;

    // A wrapper was collected: forget it (its node may get a new one).
    void forget(dom::Node* node);

    js::Realm& realm() { return m_realm; }
    dom::Document& document() { return m_document; }
    ScriptHost& host() { return m_host; }
    void changed() { ++m_document.version; }

    // Property access on wrappers (see NodeWrapper).
    bool get(dom::Node* node, const std::string& key, js::Value& out);
    bool set(dom::Node* node, const std::string& key, const js::Value& value);

    // DOM operations shared by several methods.
    void insert(dom::Node* parent, dom::Node* child, dom::Node* before);
    void remove(dom::Node* node);
    std::string serialize(const dom::Node& node, bool includeSelf) const;
    void setInnerHtml(dom::Element* element, const std::string& html);
    std::vector<dom::Element*> querySelectorAll(dom::Node* root, const std::string& selectors, bool firstOnly);

    js::Object* nodePrototype = nullptr;
    js::Object* elementPrototype = nullptr;
    js::Object* documentPrototype = nullptr;
    js::Object* textPrototype = nullptr;

private:
    void install();
    void installWindow();

    js::Realm& m_realm;
    dom::Document& m_document;
    ScriptHost& m_host;
    std::unordered_map<dom::Node*, js::Object*> m_wrappers;
};

} // namespace talon::script
