#pragma once

#include <functional>
#include <iosfwd>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "talon/css/Stylesheet.h"
#include "talon/dom/Node.h"

namespace talon::css {

using PropertyMap = std::map<std::string, std::string, std::less<>>;

struct ComputedStyle {
    // Property name -> computed value. font-size is always resolved to px.
    PropertyMap properties;

    // Custom properties (--name). Pages can define thousands of them on
    // :root, so children share their parent's map instead of copying it.
    std::shared_ptr<const PropertyMap> variables;

    const std::string* get(std::string_view name) const
    {
        auto it = properties.find(name);
        return it == properties.end() ? nullptr : &it->second;
    }
};

// A DOM node with its computed style. Text nodes have an empty style and
// use their parent's. Elements with display:none are left out.
struct StyledNode {
    const dom::Node* node = nullptr;
    ComputedStyle style;
    std::vector<std::unique_ptr<StyledNode>> children;
};

enum class Origin { UserAgent, Author };

class StyleResolver {
public:
    StyleResolver(); // starts with the built-in default stylesheet

    void addStylesheet(Stylesheet sheet, Origin origin = Origin::Author);

    std::unique_ptr<StyledNode> resolve(const dom::Document& document) const;

    // --- :hover ---
    // The element under the pointer and its ancestors.
    void setHovered(const std::vector<const dom::Element*>& chain);
    bool hasHoverRules() const { return !m_hoverCompounds.empty(); }
    // Whether some :hover selector could start or stop matching `element`.
    bool hoverMatters(const dom::Element& element) const;

    // Recomputes `node` and its descendants in place (box style pointers
    // stay valid). Says how much work the change needs.
    enum class Change { None, Paint, Layout, Structure };
    Change restyle(StyledNode& node, const ComputedStyle* parent) const;

    // `pseudo` is "", "before" or "after". When computing an element's own
    // style, `pseudoMatched` reports whether ::before / ::after rules match it.
    struct PseudoMatches {
        bool before = false, after = false;
    };
    ComputedStyle computeStyle(const dom::Element& element, const ComputedStyle* parent, std::string_view pseudo = {},
                               PseudoMatches* pseudoMatched = nullptr) const;

private:
    struct Entry {
        const Selector* selector;
        const Rule* rule;
        Origin origin;
        size_t order;
    };

    std::unique_ptr<StyledNode> build(const dom::Node& node, const ComputedStyle* parent) const;
    std::unique_ptr<StyledNode> generate(const dom::Element& element, const ComputedStyle& elementStyle, std::string_view pseudo) const;

    // Synthetic elements for ::before/::after boxes (owned here, so the
    // document itself is never modified).
    mutable std::vector<std::unique_ptr<dom::Element>> m_generated;
    void index(const Rule& rule, Origin origin);

    std::vector<std::unique_ptr<Stylesheet>> m_sheets;
    size_t m_ruleCount = 0;

    // Rules bucketed by the rightmost id / class / tag of their selector, so
    // each element only checks rules that could possibly match it.
    std::unordered_map<std::string, std::vector<Entry>> m_byId;
    std::unordered_map<std::string, std::vector<Entry>> m_byClass;
    std::unordered_map<std::string, std::vector<Entry>> m_byTag;
    std::unordered_map<std::string, std::vector<Entry>> m_byAttribute;
    std::vector<Entry> m_universal;
    std::unordered_map<std::string, std::vector<Declaration>> m_finalKeyframes;
    std::vector<const CompoundSelector*> m_hoverCompounds; // every compound with :hover
    std::unordered_set<const dom::Element*> m_hovered;
};

bool matches(const Selector& selector, const dom::Element& element);

const char* defaultStylesheet();

// Prints the styled tree, showing only properties that differ from the parent.
void dumpStyledTree(const StyledNode& node, std::ostream& out, const ComputedStyle* parent = nullptr, int depth = 0);

} // namespace talon::css
