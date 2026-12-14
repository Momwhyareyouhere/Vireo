#pragma once

#include <algorithm>
#include <functional>
#include <iosfwd>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <array>
#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "talon/css/Stylesheet.h"
#include "talon/dom/Node.h"

namespace talon::css {

// Property name -> value, as a sorted array: a style has ~20 entries, and
// a std::map node per entry made styled trees several times bigger (and
// slower to read). Call shrink() once it's complete.
class PropertyMap {
public:
    using value_type = std::pair<std::string, std::string>;
    using const_iterator = std::vector<value_type>::const_iterator;
    using iterator = std::vector<value_type>::iterator;

    const_iterator begin() const { return m_entries.begin(); }
    const_iterator end() const { return m_entries.end(); }
    iterator begin() { return m_entries.begin(); }
    iterator end() { return m_entries.end(); }
    size_t size() const { return m_entries.size(); }
    bool empty() const { return m_entries.empty(); }

    const_iterator find(std::string_view name) const
    {
        auto it = lowerBound(name);
        return it != m_entries.end() && it->first == name ? it : m_entries.end();
    }
    iterator find(std::string_view name)
    {
        auto it = lowerBound(name);
        return it != m_entries.end() && it->first == name ? m_entries.begin() + (it - m_entries.cbegin()) : m_entries.end();
    }
    bool contains(std::string_view name) const { return find(name) != end(); }

    std::string& operator[](std::string_view name)
    {
        auto it = lowerBound(name);
        if (it != m_entries.end() && it->first == name)
            return m_entries[static_cast<size_t>(it - m_entries.cbegin())].second;
        return m_entries.insert(it, { std::string(name), std::string() })->second;
    }

    // Like std::map::emplace: doesn't overwrite an existing entry.
    std::pair<iterator, bool> emplace(std::string_view name, std::string value)
    {
        auto it = lowerBound(name);
        auto index = it - m_entries.cbegin();
        if (it != m_entries.end() && it->first == name)
            return { m_entries.begin() + index, false };
        return { m_entries.insert(it, { std::string(name), std::move(value) }), true };
    }

    size_t erase(std::string_view name)
    {
        auto it = find(name);
        if (it == m_entries.end())
            return 0;
        m_entries.erase(it);
        return 1;
    }
    iterator erase(const_iterator it) { return m_entries.erase(it); }

    void shrink() { m_entries.shrink_to_fit(); }
    // Adds an entry known to sort after every existing one.
    void append(std::string name, std::string value) { m_entries.emplace_back(std::move(name), std::move(value)); }
    friend bool operator==(const PropertyMap&, const PropertyMap&) = default;

private:
    const_iterator lowerBound(std::string_view name) const
    {
        return std::lower_bound(m_entries.begin(), m_entries.end(), name, [](const value_type& e, std::string_view n) { return e.first < n; });
    }
    std::vector<value_type> m_entries;
};

// Custom properties (--name) defined on one element, on top of those it
// inherits. Pages can define thousands on :root; copying them for every
// element that adds one made styling slow, so scopes are layered instead.
struct VariableScope {
    PropertyMap own;
    std::shared_ptr<const VariableScope> parent;

    const std::string* find(std::string_view name) const
    {
        for (const VariableScope* scope = this; scope; scope = scope->parent.get()) {
            if (auto it = scope->own.find(name); it != scope->own.end())
                return &it->second;
        }
        return nullptr;
    }
};

struct ComputedStyle {
    // Property name -> computed value. font-size is always resolved to px.
    // The element's own (non-inherited) properties; while a style is being
    // computed, all of them.
    PropertyMap properties;

    // Inherited properties (color, font-*, line-height...). Most elements
    // have the same ones as their parent and share its map: storing them
    // per element made up most of a styled tree.
    std::shared_ptr<const PropertyMap> inherited;

    // Custom properties, shared with the parent unless this element adds some.
    std::shared_ptr<const VariableScope> variables;

    const std::string* get(std::string_view name) const
    {
        if (auto it = properties.find(name); it != properties.end())
            return &it->second;
        if (inherited) {
            if (auto it = inherited->find(name); it != inherited->end())
                return &it->second;
        }
        return nullptr;
    }

    // Every property, own then inherited.
    template<typename F>
    void forEach(F&& f) const
    {
        for (const auto& [name, value] : properties)
            f(name, value);
        if (inherited) {
            for (const auto& [name, value] : *inherited)
                f(name, value);
        }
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
    // A parsed sheet shared with others (the page keeps them to rebuild).
    void addStylesheet(std::shared_ptr<const Stylesheet> sheet, Origin origin = Origin::Author);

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
        // Tags, ids and classes some ancestor must have (".nav a" needs an
        // ancestor with class nav): checked against the ancestor filter.
        std::array<uint32_t, 4> ancestorHashes {};
        uint8_t ancestorHashCount = 0;
    };

    // Which tags, ids and classes the ancestors of the element being styled
    // have (a counting Bloom filter: "no" is certain, "yes" means maybe).
    // Lets descendant selectors fail without walking up the tree.
    class AncestorFilter {
    public:
        void add(uint32_t hash, int delta)
        {
            m_counts[hash & kMask] = static_cast<uint16_t>(m_counts[hash & kMask] + delta);
            m_counts[(hash >> 12) & kMask] = static_cast<uint16_t>(m_counts[(hash >> 12) & kMask] + delta);
        }
        bool mayContain(uint32_t hash) const { return m_counts[hash & kMask] && m_counts[(hash >> 12) & kMask]; }
        void element(const dom::Element& e, int delta);

    private:
        static constexpr uint32_t kMask = 4095;
        std::array<uint16_t, 4096> m_counts {};
    };
    mutable AncestorFilter* m_filter = nullptr; // set while resolve() walks the tree
    std::shared_ptr<const PropertyMap> internInherited(PropertyMap values) const;
    mutable std::unordered_multimap<size_t, std::shared_ptr<const PropertyMap>> m_inheritedMaps;

    std::unique_ptr<StyledNode> build(const dom::Node& node, const ComputedStyle* parent) const;
    std::unique_ptr<StyledNode> generate(const dom::Element& element, const ComputedStyle& elementStyle, std::string_view pseudo) const;

    // Synthetic elements for ::before/::after boxes (owned here, so the
    // document itself is never modified).
    mutable std::vector<std::unique_ptr<dom::Element>> m_generated;
    void index(const Rule& rule, Origin origin);

    std::vector<std::shared_ptr<const Stylesheet>> m_sheets;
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
