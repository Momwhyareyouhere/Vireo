#pragma once

#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "talon/css/StyleResolver.h"
#include "talon/dom/Node.h"
#include "talon/layout/Layout.h"
#include "talon/net/URL.h"
#include "talon/script/Engine.h"

// The DOM as page scripts see it. Native operations work on node handles;
// the DOM classes themselves (Node, Element, document, window, events,
// timers) are JavaScript, in DomScript.cpp.
namespace talon::script {

// A request from fetch() or XMLHttpRequest.
struct FetchRequest {
    std::string method = "GET";
    std::string url;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    std::string credentials = "same-origin"; // omit, same-origin or include
};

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
    // Starts a request in the background; the page hands the result to
    // fetchDone() later.
    virtual void fetch(double id, const FetchRequest& request) = 0;
    // localStorage for the page's origin, as JSON ({"key": "value", ...});
    // empty when nothing is saved (or saving is off).
    virtual std::string loadStorage() = 0;
    virtual void saveStorage(const std::string& json) = 0;
    // A <script> was put into the document by a script (not yet started).
    virtual void scriptInserted(dom::Element& script) = 0;
};

class DomBindings {
public:
    DomBindings(Engine& engine, dom::Document& document, ScriptHost& host);

    // Fires an event at a node (it bubbles). False if a listener called
    // preventDefault().
    bool dispatch(const dom::Node* target, const std::string& type, bool bubbles = true);
    void setReadyState(const std::string& state);
    // document.currentScript while a classic script runs (nullptr after).
    void setCurrentScript(const dom::Node* script);
    // After a relayout: ResizeObservers hear about size changes.
    void layoutChanged() { callHook("layoutChanged"); }
    // A request finished: `result` is JSON {status, statusText, url,
    // headers: [[name, value]...], body} or {error}.
    void fetchDone(double id, const std::string& result);
    // Runs the timers that are due; how many ran.
    int runTimers();
    // Milliseconds until the next timer is due, if any.
    std::optional<double> nextTimer();

    // Handles for nodes (what the JavaScript side holds).
    double handle(const dom::Node* node);
    dom::Node* node(double handle) const;

    Engine& engine() { return m_engine; }
    dom::Document& document() { return m_document; }
    ScriptHost& host() { return m_host; }
    void changed() { ++m_document.version; }

    // Scripts that have run or never will (innerHTML ones): each runs once.
    std::unordered_set<const dom::Node*> startedScripts;
    // Tells the host about scripts in a subtree just put in the document.
    void inserted(dom::Node& node);

private:
    double callHook(const char* name, const std::string& argument = {}, double number = 0);

    Engine& m_engine;
    dom::Document& m_document;
    ScriptHost& m_host;
    std::vector<dom::Node*> m_nodes { nullptr }; // handle -> node (0 is null)
    std::unordered_map<const dom::Node*, double> m_handles;
};

} // namespace talon::script
