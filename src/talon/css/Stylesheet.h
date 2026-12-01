#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace talon::css {

struct SimpleSelector {
    enum class Type { Universal, Tag, Id, Class, Attribute, PseudoClass };

    Type type = Type::Universal;
    std::string name;  // tag, id, class, attribute or pseudo-class name
    std::string value; // attribute value
    std::string op;    // attribute operator: "", "=", "~=", "^=", "$=", "*=", "|="
    std::vector<SimpleSelector> argument; // for :not(...)
};

enum class Combinator { None, Descendant, Child, NextSibling, SubsequentSibling };

struct CompoundSelector {
    Combinator combinator = Combinator::None; // relation to the previous compound
    std::vector<SimpleSelector> parts;
};

struct Selector {
    std::vector<CompoundSelector> compounds; // left to right
    uint32_t specificity = 0;                // (ids << 20) | (classes << 10) | tags
    std::string pseudoElement;               // "before" or "after" for p::before, else empty
};

struct Declaration {
    std::string property; // lowercase
    std::string value;
    bool important = false;
};

struct Rule {
    std::vector<Selector> selectors;
    std::vector<Declaration> declarations;
};

// An @font-face rule.
struct FontFace {
    std::string family;
    std::vector<std::string> sources; // font file URLs in order of preference (formats Vireo can read)
    int minWeight = 400, maxWeight = 400;
    bool italic = false;
    bool coversLatin = true; // unicode-range includes basic Latin letters
};

struct Stylesheet {
    std::vector<Rule> rules;
    std::vector<FontFace> fontFaces;
    // @keyframes name -> declarations of its final keyframe ("to" / "100%").
    // Vireo doesn't run animations; it shows their end state.
    std::unordered_map<std::string, std::vector<Declaration>> finalKeyframes;
};

// `viewportWidth` decides which @media (min-width/max-width) blocks apply.
Stylesheet parseStylesheet(std::string_view css, int viewportWidth = 1280);
std::vector<Declaration> parseDeclarations(std::string_view block);
std::optional<Selector> parseSelector(std::string_view text);

// Whether a media query list ("(max-width: 600px), print") applies.
bool mediaQueryMatches(std::string_view query, int viewportWidth);

// The URL inside a CSS url(...) value, if `value` is one.
std::optional<std::string> cssUrl(std::string_view value);

// Rewrites every url(...) in the sheet with `resolve` (e.g. to make URLs in
// an external stylesheet absolute relative to that stylesheet).
void rewriteUrls(Stylesheet& sheet, const std::function<std::string(std::string_view)>& resolve);

} // namespace talon::css
