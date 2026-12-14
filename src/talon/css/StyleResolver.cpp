#include "talon/css/StyleResolver.h"

#include "talon/css/Length.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cctype>
#include <tuple>
#include <ostream>

namespace talon::css {

using dom::Element;

namespace {

// ---------------------------------------------------------------------------
// Selector matching
// ---------------------------------------------------------------------------

const Element* parentElement(const Element& element)
{
    const dom::Node* parent = element.parent();
    return parent && parent->isElement() ? static_cast<const Element*>(parent) : nullptr;
}

const Element* siblingElement(const Element& element, bool previous)
{
    const dom::Node* parent = element.parent();
    if (!parent)
        return nullptr;
    const auto& siblings = parent->children();
    auto it = std::find_if(siblings.begin(), siblings.end(), [&](const auto& c) { return c.get() == &element; });
    if (previous) {
        while (it != siblings.begin()) {
            --it;
            if ((*it)->isElement())
                return static_cast<const Element*>(it->get());
        }
    } else {
        while (it != siblings.end() && ++it != siblings.end()) {
            if ((*it)->isElement())
                return static_cast<const Element*>(it->get());
        }
    }
    return nullptr;
}

bool isWhitespace(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; }

// Calls `fn` for each whitespace-separated word.
template <typename Fn>
void forEachWord(std::string_view s, Fn fn)
{
    size_t pos = 0;
    while (pos < s.size()) {
        while (pos < s.size() && isWhitespace(s[pos]))
            ++pos;
        size_t start = pos;
        while (pos < s.size() && !isWhitespace(s[pos]))
            ++pos;
        if (pos > start)
            fn(s.substr(start, pos - start));
    }
}

bool containsWord(std::string_view list, std::string_view word)
{
    bool found = false;
    forEachWord(list, [&](std::string_view w) { found = found || w == word; });
    return found;
}

// The hovered elements, while a StyleResolver computes styles.
thread_local const std::unordered_set<const Element*>* t_hovered = nullptr;

bool matchesSimple(const SimpleSelector& s, const Element& e)
{
    using Type = SimpleSelector::Type;
    switch (s.type) {
    case Type::Universal:
        return true;
    case Type::Tag:
        return e.tagName() == s.name;
    case Type::Id: {
        const std::string* id = e.getAttribute("id");
        return id && *id == s.name;
    }
    case Type::Class:
        return e.hasClass(s.name);
    case Type::Attribute: {
        const std::string* value = e.getAttribute(s.name);
        if (!value)
            return false;
        const std::string& v = *value;
        if (s.op.empty())
            return true;
        if (s.op == "=")
            return v == s.value;
        if (s.op == "~=")
            return containsWord(v, s.value);
        if (s.op == "|=")
            return v == s.value || v.starts_with(s.value + "-");
        if (s.value.empty())
            return false;
        if (s.op == "^=")
            return v.starts_with(s.value);
        if (s.op == "$=")
            return v.ends_with(s.value);
        if (s.op == "*=")
            return v.find(s.value) != std::string::npos;
        return false;
    }
    case Type::PseudoClass:
        if (s.name == "first-child")
            return !siblingElement(e, true);
        if (s.name == "last-child")
            return !siblingElement(e, false);
        if (s.name == "only-child")
            return !siblingElement(e, true) && !siblingElement(e, false);
        if (s.name == "root")
            return e.parent() && e.parent()->type() == dom::NodeType::Document;
        if (s.name == "empty")
            return std::all_of(e.children().begin(), e.children().end(), [](const auto& c) {
                return c->type() == dom::NodeType::Comment
                    || (c->isText() && static_cast<const dom::Text&>(*c).data().empty());
            });
        if (s.name == "hover")
            return t_hovered && t_hovered->contains(&e);
        if (s.name == "link" || s.name == "any-link")
            return (e.tagName() == "a" || e.tagName() == "area") && e.hasAttribute("href");
        if (s.name == "not")
            return !std::all_of(s.argument.begin(), s.argument.end(), [&](const auto& a) { return matchesSimple(a, e); });
        return false; // "never" and anything unsupported
    }
    return false;
}

bool matchesCompound(const CompoundSelector& compound, const Element& e)
{
    return std::all_of(compound.parts.begin(), compound.parts.end(), [&](const auto& s) { return matchesSimple(s, e); });
}

// Matches right to left: compound `i` against `e`, then walks the tree.
bool matchesFrom(const Selector& selector, size_t i, const Element& e)
{
    const CompoundSelector& compound = selector.compounds[i];
    if (!matchesCompound(compound, e))
        return false;
    if (i == 0)
        return true;

    switch (compound.combinator) {
    case Combinator::Child: {
        const Element* parent = parentElement(e);
        return parent && matchesFrom(selector, i - 1, *parent);
    }
    case Combinator::Descendant:
        for (const Element* a = parentElement(e); a; a = parentElement(*a)) {
            if (matchesFrom(selector, i - 1, *a))
                return true;
        }
        return false;
    case Combinator::NextSibling: {
        const Element* previous = siblingElement(e, true);
        return previous && matchesFrom(selector, i - 1, *previous);
    }
    case Combinator::SubsequentSibling:
        for (const Element* s = siblingElement(e, true); s; s = siblingElement(*s, true)) {
            if (matchesFrom(selector, i - 1, *s))
                return true;
        }
        return false;
    case Combinator::None:
        return false;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Cascade helpers
// ---------------------------------------------------------------------------

bool isInherited(std::string_view property)
{
    static constexpr std::string_view inherited[] = {
        "border-collapse", "border-spacing", "caption-side", "color", "color-scheme", "cursor", "direction",
        "empty-cells", "font-family", "font-size", "font-style", "font-variant", "font-weight", "letter-spacing",
        "line-height", "list-style-image", "list-style-position", "list-style-type", "quotes", "tab-size",
        "text-align", "text-indent", "text-transform", "visibility", "white-space", "word-break", "word-spacing",
        "overflow-wrap",
    };
    return std::find(std::begin(inherited), std::end(inherited), property) != std::end(inherited);
}

std::string_view trimView(std::string_view s)
{
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t'))
        s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t'))
        s.remove_suffix(1);
    return s;
}

void appendCodePoint(std::string& out, uint32_t cp)
{
    if (cp < 0x80) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

std::string lowercase(std::string_view s)
{
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c + ('a' - 'A'));
    }
    return out;
}

// Splits a value on top-level whitespace: "1px solid rgb(0, 0, 0)" -> 3 parts.
std::vector<std::string> splitValue(std::string_view value)
{
    std::vector<std::string> parts;
    std::string current;
    int depth = 0;
    for (char c : value) {
        if (c == '(')
            ++depth;
        else if (c == ')' && depth > 0)
            --depth;
        if (isWhitespace(c) && depth == 0) {
            if (!current.empty())
                parts.push_back(std::move(current));
            current.clear();
        } else {
            current += c;
        }
    }
    if (!current.empty())
        parts.push_back(std::move(current));
    return parts;
}

void setBox(PropertyMap& style, std::string_view prefix, std::string_view suffix, std::string_view value)
{
    auto v = splitValue(value);
    if (v.empty() || v.size() > 4)
        return;
    const std::string& top = v[0];
    const std::string& right = v.size() > 1 ? v[1] : top;
    const std::string& bottom = v.size() > 2 ? v[2] : top;
    const std::string& left = v.size() > 3 ? v[3] : right;
    auto key = [&](std::string_view side) { return std::string(prefix) + "-" + std::string(side) + std::string(suffix); };
    style[key("top")] = top;
    style[key("right")] = right;
    style[key("bottom")] = bottom;
    style[key("left")] = left;
}

bool isBorderStyle(std::string_view v)
{
    for (std::string_view s : { "none", "hidden", "solid", "dashed", "dotted", "double", "groove", "ridge", "inset", "outset" }) {
        if (v == s)
            return true;
    }
    return false;
}

void setBorderSide(PropertyMap& style, std::string_view side, std::string_view value)
{
    std::string width = "medium", borderStyle = "none", color = "currentcolor";
    for (const std::string& part : splitValue(value)) {
        std::string l = lowercase(part);
        if (isBorderStyle(l))
            borderStyle = l;
        else if ((l[0] >= '0' && l[0] <= '9') || l[0] == '.' || l == "thin" || l == "medium" || l == "thick")
            width = l;
        else
            color = part;
    }
    std::string base = "border-" + std::string(side);
    style[base + "-width"] = width;
    style[base + "-style"] = borderStyle;
    style[base + "-color"] = color;
}

bool isFontSizeToken(std::string_view t)
{
    for (std::string_view k : { "xx-small", "x-small", "small", "medium", "large", "x-large", "xx-large", "xxx-large", "smaller", "larger" }) {
        if (t == k)
            return true;
    }
    return !t.empty() && ((t[0] >= '0' && t[0] <= '9') || t[0] == '.');
}

// font: [style] [variant] [weight] size[/line-height] family
void setFont(PropertyMap& style, std::string_view value)
{
    auto parts = splitValue(value);
    std::string fontStyle = "normal", weight = "normal", variant = "normal", lineHeight = "normal";
    size_t i = 0;
    for (; i < parts.size(); ++i) {
        std::string l = lowercase(parts[i]);
        if (isFontSizeToken(l) && !(l.size() == 3 && l[1] == '0' && l[2] == '0')) // 400 is a weight
            break;
        if (l == "italic" || l == "oblique")
            fontStyle = l;
        else if (l == "small-caps")
            variant = l;
        else if (l == "bold" || l == "bolder" || l == "lighter" || (l.size() == 3 && l[1] == '0' && l[2] == '0'))
            weight = l;
        else if (l != "normal")
            return; // system font keywords (caption, menu...) and garbage: ignore
    }
    if (i >= parts.size())
        return;

    std::string size = parts[i++];
    if (size_t slash = size.find('/'); slash != std::string::npos) {
        lineHeight = size.substr(slash + 1);
        size = size.substr(0, slash);
    }
    if (i < parts.size() && parts[i].starts_with('/')) {
        lineHeight = parts[i].size() > 1 ? parts[i].substr(1) : (i + 1 < parts.size() ? parts[++i] : lineHeight);
        ++i;
    }
    std::string family;
    for (; i < parts.size(); ++i)
        family += (family.empty() ? "" : " ") + parts[i];
    if (family.empty())
        return;

    style["font-style"] = fontStyle;
    style["font-variant"] = variant;
    style["font-weight"] = weight;
    style["font-size"] = size;
    style["line-height"] = lineHeight;
    style["font-family"] = family;
}

// Properties Vireo never reads (it doesn't run animations or transitions):
// not stored, so a "* { transition-duration: 0s }" doesn't cost every element.
bool ignoredProperty(std::string_view name)
{
    return name.starts_with("transition") || name == "animation-duration" || name == "animation-delay" || name == "animation-timing-function"
        || name == "animation-direction" || name == "animation-play-state" || name == "scroll-behavior" || name == "will-change"
        || name.starts_with("scroll-snap") || name.starts_with("-webkit-tap-highlight") || name == "-webkit-font-smoothing"
        || name == "-moz-osx-font-smoothing" || name == "text-rendering" || name == "font-feature-settings" || name == "touch-action";
}

void applyDeclaration(PropertyMap& style, const ComputedStyle* parent, const std::string& name, const std::string& value)
{
    if (ignoredProperty(name))
        return;
    std::string keyword = lowercase(value);
    if (keyword == "inherit" || (keyword == "unset" && isInherited(name))) {
        const std::string* inherited = parent ? parent->get(name) : nullptr;
        if (inherited)
            style[name] = *inherited;
        else
            style.erase(name);
        return;
    }
    if (keyword == "initial" || keyword == "unset" || keyword == "revert") {
        style.erase(name);
        return;
    }

    if (name == "margin" || name == "padding") {
        setBox(style, name, "", value);
    } else if (name == "border-width" || name == "border-style" || name == "border-color") {
        setBox(style, "border", name.substr(6), value);
    } else if (name == "border") {
        for (std::string_view side : { "top", "right", "bottom", "left" })
            setBorderSide(style, side, value);
    } else if (name == "border-top" || name == "border-right" || name == "border-bottom" || name == "border-left") {
        setBorderSide(style, std::string_view(name).substr(7), value);
    } else if (name == "font") {
        setFont(style, value);
    } else if (name == "animation") {
        // Each comma-separated animation: pick out name, fill mode and count.
        std::string names, fills, counts;
        size_t start = 0;
        int depth = 0;
        std::string list = value + ",";
        for (size_t i = 0; i < list.size(); ++i) {
            if (list[i] == '(') ++depth;
            else if (list[i] == ')') --depth;
            if (list[i] != ',' || depth != 0)
                continue;
            std::string animationName = "none", fill = "none", count = "1";
            for (const std::string& part : splitValue(std::string_view(list).substr(start, i - start))) {
                std::string l = lowercase(part);
                bool isTime = !l.empty() && ((l[0] >= '0' && l[0] <= '9') || l[0] == '.') && (l.ends_with("s"));
                bool isNumber = !l.empty() && l.find_first_not_of("0123456789.") == std::string::npos;
                if (l == "forwards" || l == "backwards" || l == "both")
                    fill = l;
                else if (l == "infinite" || isNumber)
                    count = l;
                else if (isTime || l.find('(') != std::string::npos
                         || l == "ease" || l == "linear" || l == "ease-in" || l == "ease-out" || l == "ease-in-out"
                         || l == "step-start" || l == "step-end" || l == "normal" || l == "reverse" || l == "alternate"
                         || l == "alternate-reverse" || l == "running" || l == "paused" || l == "none")
                    continue;
                else
                    animationName = part;
            }
            names += (names.empty() ? "" : ",") + animationName;
            fills += (fills.empty() ? "" : ",") + fill;
            counts += (counts.empty() ? "" : ",") + count;
            start = i + 1;
        }
        style["animation-name"] = names;
        style["animation-fill-mode"] = fills;
        style["animation-iteration-count"] = counts;
    } else if (name == "grid-row" || name == "grid-column") {
        // "1 / 3", "span 2", "header"
        std::string_view v = value;
        size_t slash = v.find('/');
        std::string start(slash == std::string_view::npos ? v : v.substr(0, slash));
        std::string end = slash == std::string_view::npos ? "" : std::string(v.substr(slash + 1));
        auto clean = [](std::string t) {
            t.erase(0, t.find_first_not_of(" \t"));
            t.erase(t.find_last_not_of(" \t") + 1);
            return t;
        };
        start = clean(start);
        end = clean(end);
        bool isName = !start.empty() && !(start[0] >= '0' && start[0] <= '9') && start[0] != '-' && start != "auto" && !start.starts_with("span");
        if (end.empty())
            end = isName ? start : "auto";
        style[name + "-start"] = start;
        style[name + "-end"] = end;
    } else if (name == "grid-area") {
        // "name" or "row-start / column-start / row-end / column-end"
        std::vector<std::string> parts;
        size_t pos = 0;
        std::string v = value;
        while (true) {
            size_t slash = v.find('/', pos);
            std::string part = v.substr(pos, slash == std::string::npos ? std::string::npos : slash - pos);
            part.erase(0, part.find_first_not_of(" \t"));
            part.erase(part.find_last_not_of(" \t") + 1);
            parts.push_back(part);
            if (slash == std::string::npos)
                break;
            pos = slash + 1;
        }
        auto isName = [](const std::string& t) { return !t.empty() && !(t[0] >= '0' && t[0] <= '9') && t[0] != '-' && t != "auto" && !t.starts_with("span"); };
        std::string rowStart = parts[0];
        std::string colStart = parts.size() > 1 ? parts[1] : (isName(rowStart) ? rowStart : "auto");
        std::string rowEnd = parts.size() > 2 ? parts[2] : (isName(rowStart) ? rowStart : "auto");
        std::string colEnd = parts.size() > 3 ? parts[3] : (isName(colStart) ? colStart : "auto");
        style["grid-row-start"] = rowStart;
        style["grid-column-start"] = colStart;
        style["grid-row-end"] = rowEnd;
        style["grid-column-end"] = colEnd;
    } else if (name == "grid-template") {
        // "none", "<rows> / <columns>", or "'a a' 40px 'b c' 1fr / 100px 1fr"
        std::string v = value;
        if (lowercase(v) == "none") {
            style["grid-template-rows"] = "none";
            style["grid-template-columns"] = "none";
            style["grid-template-areas"] = "none";
            return;
        }
        size_t slash = std::string::npos;
        int depth = 0;
        char quote = 0;
        for (size_t i = 0; i < v.size(); ++i) {
            char c = v[i];
            if (quote) {
                if (c == quote)
                    quote = 0;
            } else if (c == '"' || c == '\'') {
                quote = c;
            } else if (c == '(') {
                ++depth;
            } else if (c == ')') {
                --depth;
            } else if (c == '/' && depth == 0) {
                slash = i;
            }
        }
        std::string rows = v.substr(0, slash);
        std::string columns = slash == std::string::npos ? "none" : v.substr(slash + 1);
        if (rows.find_first_of("\"'") != std::string::npos) {
            // Area strings, each optionally followed by its row size.
            std::string areas, sizes;
            size_t i = 0;
            while (i < rows.size()) {
                char c = rows[i];
                if (c == '"' || c == '\'') {
                    size_t close = rows.find(c, i + 1);
                    if (close == std::string::npos)
                        break;
                    if (!areas.empty() && !sizes.empty() && sizes.back() != ' ')
                        sizes += " ";
                    else if (!areas.empty())
                        sizes += "auto ";
                    areas += (areas.empty() ? "" : " ") + rows.substr(i, close - i + 1);
                    i = close + 1;
                    // A size right after the string belongs to that row.
                    size_t next = rows.find_first_not_of(" \t\n", i);
                    if (next != std::string::npos && rows[next] != '"' && rows[next] != '\'') {
                        size_t endSize = rows.find_first_of("\"'", next);
                        std::string size = rows.substr(next, endSize == std::string::npos ? std::string::npos : endSize - next);
                        size.erase(size.find_last_not_of(" \t\n") + 1);
                        sizes += size + " ";
                        i = endSize == std::string::npos ? rows.size() : endSize;
                    }
                } else {
                    ++i;
                }
            }
            style["grid-template-areas"] = areas;
            style["grid-template-rows"] = sizes.empty() ? "none" : sizes;
        } else {
            style["grid-template-rows"] = rows;
        }
        style["grid-template-columns"] = columns;
    } else if (name == "place-items" || name == "place-self" || name == "place-content") {
        auto parts = splitValue(value);
        std::string suffix = name.substr(6); // items / self / content
        if (!parts.empty()) {
            style["align-" + suffix] = parts[0];
            style["justify-" + suffix] = parts.size() > 1 ? parts[1] : parts[0];
        }
    } else if (name == "border-radius") {
        // "a [b [c [d]]] [/ e [f [g [h]]]]" -> four corners, each "x [y]"
        std::string v = value;
        size_t slash = v.find('/');
        auto horizontal = splitValue(v.substr(0, slash));
        auto vertical = slash == std::string::npos ? horizontal : splitValue(v.substr(slash + 1));
        auto corner = [](const std::vector<std::string>& l, int i) -> std::string {
            if (l.empty())
                return "0";
            // CSS order: top-left, top-right, bottom-right, bottom-left
            static const int map[4][4] = { { 0, 0, 0, 0 }, { 0, 1, 0, 1 }, { 0, 1, 2, 1 }, { 0, 1, 2, 3 } };
            return l[static_cast<size_t>(map[std::min<size_t>(l.size(), 4) - 1][i])];
        };
        static const char* corners[] = { "border-top-left-radius", "border-top-right-radius", "border-bottom-right-radius", "border-bottom-left-radius" };
        for (int i = 0; i < 4; ++i) {
            std::string h = corner(horizontal, i), vv = corner(vertical, i);
            style[corners[i]] = h == vv ? h : h + " " + vv;
        }
    } else if (name == "inset") {
        auto v = splitValue(value);
        if (!v.empty() && v.size() <= 4) {
            style["top"] = v[0];
            style["right"] = v.size() > 1 ? v[1] : v[0];
            style["bottom"] = v.size() > 2 ? v[2] : v[0];
            style["left"] = v.size() > 3 ? v[3] : (v.size() > 1 ? v[1] : v[0]);
        }
    } else if (name == "flex") {
        // flex: none | auto | <grow> [<shrink>] [<basis>]
        auto parts = splitValue(value);
        std::string grow = "0", shrink = "1", basis = "auto";
        if (parts.size() == 1 && lowercase(parts[0]) == "none") {
            shrink = "0";
        } else if (parts.size() == 1 && lowercase(parts[0]) == "auto") {
            grow = "1";
        } else {
            bool sawGrow = false;
            basis = "0%";
            for (const std::string& part : parts) {
                bool isNumber = part.find_first_not_of("0123456789.") == std::string::npos;
                if (isNumber && !sawGrow) {
                    grow = part;
                    sawGrow = true;
                } else if (isNumber) {
                    shrink = part;
                } else {
                    basis = part;
                }
            }
            if (!sawGrow)
                grow = "1"; // "flex: 200px" means 1 1 200px
        }
        style["flex-grow"] = grow;
        style["flex-shrink"] = shrink;
        style["flex-basis"] = basis;
    } else if (name == "flex-flow") {
        for (const std::string& part : splitValue(value)) {
            std::string l = lowercase(part);
            if (l == "wrap" || l == "nowrap" || l == "wrap-reverse")
                style["flex-wrap"] = l;
            else
                style["flex-direction"] = l;
        }
    } else if (name == "gap" || name == "grid-gap") {
        auto parts = splitValue(value);
        if (!parts.empty()) {
            style["row-gap"] = parts[0];
            style["column-gap"] = parts.size() > 1 ? parts[1] : parts[0];
        }
    } else if (name == "list-style") {
        for (const std::string& part : splitValue(value)) {
            std::string l = lowercase(part);
            if (l == "inside" || l == "outside")
                style["list-style-position"] = l;
            else if (l.starts_with("url("))
                style["list-style-image"] = part;
            else
                style["list-style-type"] = l; // includes "none"
        }
    } else if (name == "background") {
        // [color] [url()] [position [/ size]] [repeat] [attachment] [box] — any order.
        std::string color = "transparent", image = "none", repeat, position, size;
        bool afterSlash = false;
        auto isRepeat = [](std::string_view v) { return v == "repeat" || v == "no-repeat" || v == "repeat-x" || v == "repeat-y" || v == "space" || v == "round"; };
        auto isPosition = [](std::string_view v) {
            return v == "left" || v == "right" || v == "top" || v == "bottom" || v == "center"
                || (!v.empty() && ((v[0] >= '0' && v[0] <= '9') || v[0] == '-' || v[0] == '.'));
        };
        std::vector<std::string> parts;
        for (const std::string& raw : splitValue(value)) {
            // Split "center/cover" into "center", "/", "cover".
            size_t slash = raw.find('/');
            if (slash == std::string::npos || raw.starts_with("url(") || raw.find('(') != std::string::npos) {
                parts.push_back(raw);
                continue;
            }
            if (slash > 0)
                parts.push_back(raw.substr(0, slash));
            parts.push_back("/");
            if (slash + 1 < raw.size())
                parts.push_back(raw.substr(slash + 1));
        }
        for (const std::string& part : parts) {
            std::string l = lowercase(part);
            if (l == "/") {
                afterSlash = true;
            } else if (l.starts_with("url(") || l.ends_with("gradient(") || l.find("gradient(") != std::string::npos) {
                image = part;
            } else if (l == "none") {
                image = "none";
            } else if (isRepeat(l)) {
                repeat += (repeat.empty() ? "" : " ") + l;
            } else if (afterSlash && (isPosition(l) || l == "cover" || l == "contain" || l == "auto")) {
                size += (size.empty() ? "" : " ") + l;
            } else if (isPosition(l)) {
                position += (position.empty() ? "" : " ") + l;
            } else if (l == "scroll" || l == "fixed" || l == "local" || l.ends_with("-box") || l == "text") {
                // attachment / origin / clip: not used yet
            } else {
                color = part;
            }
        }
        style["background-color"] = color;
        style["background-image"] = image;
        style["background-repeat"] = repeat.empty() ? "repeat" : repeat;
        style["background-position"] = position.empty() ? "0% 0%" : position;
        style["background-size"] = size.empty() ? "auto" : size;
    } else {
        style[name] = value;
    }
}

// Resolves a font-size value to px, relative to the parent's font size.
double resolveFontSize(std::string_view value, double parentPx)
{
    std::string v = lowercase(value);
    static const std::pair<std::string_view, double> keywords[] = {
        { "xx-small", 9 }, { "x-small", 10 }, { "small", 13 }, { "medium", 16 },
        { "large", 18 }, { "x-large", 24 }, { "xx-large", 32 }, { "xxx-large", 48 },
    };
    for (auto [name, px] : keywords) {
        if (v == name)
            return px;
    }
    if (v == "smaller")
        return parentPx / 1.2;
    if (v == "larger")
        return parentPx * 1.2;

    if (v.starts_with("calc(") || v.starts_with("min(") || v.starts_with("max(") || v.starts_with("clamp(")) {
        LengthContext context;
        context.fontSize = static_cast<float>(parentPx); // em in font-size means the parent's size
        context.percentBase = static_cast<float>(parentPx);
        return resolveLength(v, context).value_or(parentPx);
    }

    double number = 0;
    auto [end, error] = std::from_chars(v.data(), v.data() + v.size(), number);
    if (error != std::errc())
        return parentPx; // var() leftovers, garbage: keep the parent size
    std::string_view unit(end, static_cast<size_t>(v.data() + v.size() - end));
    if (unit == "px" || (unit.empty() && number == 0))
        return number;
    if (unit == "em")
        return number * parentPx;
    if (unit == "rem")
        return number * 16;
    if (unit == "%")
        return number * parentPx / 100;
    if (unit == "pt")
        return number * 4 / 3;
    if (unit == "ex" || unit == "ch")
        return number * parentPx / 2;
    if (unit == "vw")
        return number * 1280 / 100;
    if (unit == "vh")
        return number * 720 / 100;
    return parentPx;
}

std::string formatPx(double px)
{
    // Two decimals at most, no trailing zeros: "12px", "12.5px", "0.33px"
    char buffer[64];
    std::snprintf(buffer, sizeof buffer, "%.2f", std::round(px * 100) / 100);
    std::string out = buffer;
    while (out.find('.') != std::string::npos && (out.back() == '0' || out.back() == '.')) {
        bool dot = out.back() == '.';
        out.pop_back();
        if (dot)
            break;
    }
    if (out == "-0")
        out = "0";
    return out + "px";
}

// Replaces var(--name, fallback) with custom property values.
std::string substituteVariables(std::string_view value, const VariableScope* variables, int depth = 0)
{
    std::string out;
    size_t pos = 0;
    while (pos < value.size()) {
        size_t start = value.find("var(", pos);
        if (start == std::string_view::npos || depth > 8) {
            out.append(value.substr(pos));
            break;
        }
        out.append(value.substr(pos, start - pos));

        // Find the matching ')'.
        size_t i = start + 4;
        int nesting = 1;
        for (; i < value.size() && nesting > 0; ++i) {
            if (value[i] == '(')
                ++nesting;
            else if (value[i] == ')')
                --nesting;
        }
        std::string_view inside = value.substr(start + 4, i - start - 5);
        size_t comma = inside.find(',');
        std::string name(inside.substr(0, comma));
        name.erase(std::remove_if(name.begin(), name.end(), isWhitespace), name.end());

        std::string replacement;
        if (const std::string* found = variables ? variables->find(name) : nullptr)
            replacement = *found;
        else if (comma != std::string_view::npos)
            replacement = std::string(inside.substr(comma + 1));
        out += substituteVariables(replacement, variables, depth + 1);
        pos = i;
    }
    // Trim the whitespace a fallback like "var(--x, red)" leaves behind.
    size_t first = out.find_first_not_of(" \t\n");
    size_t last = out.find_last_not_of(" \t\n");
    return first == std::string::npos ? std::string {} : out.substr(first, last - first + 1);
}

} // namespace

namespace {

// "50" -> "50px", "50%" -> "50%", junk -> nullopt
std::optional<std::string> htmlLength(const std::string* value)
{
    if (!value)
        return std::nullopt;
    std::string v = *value;
    v.erase(0, v.find_first_not_of(" \t"));
    size_t digits = v.find_first_not_of("0123456789.");
    if (digits == 0 || v.empty())
        return std::nullopt;
    if (digits != std::string::npos && v[digits] == '%')
        return v.substr(0, digits + 1);
    return v.substr(0, digits) + "px";
}

const Element* ancestorTable(const Element& element)
{
    for (const dom::Node* n = element.parent(); n; n = n->parent()) {
        if (n->isElement() && static_cast<const Element*>(n)->tagName() == "table")
            return static_cast<const Element*>(n);
    }
    return nullptr;
}

} // namespace

// Old HTML attributes that browsers map to CSS ("presentational hints"):
// they lose to any real CSS rule.
std::vector<Declaration> presentationalHints(const Element& e)
{
    std::vector<Declaration> hints;
    auto add = [&](std::string property, std::string value) { hints.push_back({ std::move(property), std::move(value), false }); };
    const std::string& tag = e.tagName();
    bool isCell = tag == "td" || tag == "th";

    if (tag == "table" || isCell || tag == "col" || tag == "hr" || tag == "iframe") {
        if (auto w = htmlLength(e.getAttribute("width")))
            add("width", *w);
    }
    if (tag == "table" || isCell || tag == "tr") {
        if (auto h = htmlLength(e.getAttribute("height")))
            add("height", *h);
    }
    if (const std::string* bg = e.getAttribute("bgcolor"))
        add("background-color", *bg);
    if (const std::string* align = e.getAttribute("align")) {
        std::string a = *align;
        for (char& c : a)
            c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
        if (tag == "table") {
            if (a == "center") {
                add("margin-left", "auto");
                add("margin-right", "auto");
            } else if (a == "left" || a == "right") {
                add("float", a);
            }
        } else if (isCell || tag == "tr" || tag == "div" || tag == "p" || tag.starts_with("h")) {
            add("text-align", a == "middle" ? "center" : a);
        }
    }
    if (const std::string* valign = e.getAttribute("valign"))
        add("vertical-align", *valign);
    if (tag == "table") {
        if (auto spacing = htmlLength(e.getAttribute("cellspacing")))
            add("border-spacing", *spacing);
        if (auto border = htmlLength(e.getAttribute("border")); border && *border != "0px")
            add("border", *border + " outset gray");
    }
    if (isCell) {
        if (const Element* table = ancestorTable(e)) {
            if (auto padding = htmlLength(table->getAttribute("cellpadding")))
                add("padding", *padding);
            if (auto border = htmlLength(table->getAttribute("border")); border && *border != "0px")
                add("border", "1px inset gray");
        }
        if (e.hasAttribute("nowrap"))
            add("white-space", "nowrap");
    }
    if (tag == "font") {
        if (const std::string* color = e.getAttribute("color"))
            add("color", *color);
        if (const std::string* face = e.getAttribute("face"))
            add("font-family", *face);
        if (const std::string* size = e.getAttribute("size")) {
            static const char* sizes[] = { "x-small", "small", "medium", "large", "x-large", "xx-large", "xxx-large" };
            int n = 3;
            std::from_chars(size->data() + (size->starts_with('+') ? 1 : 0), size->data() + size->size(), n);
            if (size->starts_with('+') || size->starts_with('-'))
                n = 3 + (size->starts_with('-') ? -std::abs(n) : n);
            add("font-size", sizes[std::clamp(n, 1, 7) - 1]);
        }
    }
    if (tag == "body") {
        if (const std::string* text = e.getAttribute("text"))
            add("color", *text);
    }
    return hints;
}

// FNV-1a of a kind marker ('t' tag, '#' id, '.' class) and a name.
uint32_t selectorHash(char kind, std::string_view name)
{
    uint32_t h = 2166136261u;
    h = (h ^ static_cast<unsigned char>(kind)) * 16777619u;
    for (char c : name)
        h = (h ^ static_cast<unsigned char>(c)) * 16777619u;
    return h;
}

bool matches(const Selector& selector, const Element& element)
{
    return !selector.compounds.empty() && matchesFrom(selector, selector.compounds.size() - 1, element);
}

StyleResolver::StyleResolver()
{
    addStylesheet(parseStylesheet(defaultStylesheet()), Origin::UserAgent);
}

void StyleResolver::addStylesheet(Stylesheet sheet, Origin origin)
{
    addStylesheet(std::make_shared<const Stylesheet>(std::move(sheet)), origin);
}

void StyleResolver::addStylesheet(std::shared_ptr<const Stylesheet> sheet, Origin origin)
{
    for (const auto& [name, declarations] : sheet->finalKeyframes)
        m_finalKeyframes[name] = declarations; // later sheets win
    m_sheets.push_back(std::move(sheet));
    for (const Rule& rule : m_sheets.back()->rules)
        index(rule, origin);
}

void StyleResolver::index(const Rule& rule, Origin origin)
{
    size_t order = m_ruleCount++;
    for (const Selector& selector : rule.selectors) {
        for (const CompoundSelector& compound : selector.compounds) {
            bool hasHover = std::any_of(compound.parts.begin(), compound.parts.end(), [](const auto& p) {
                return p.type == SimpleSelector::Type::PseudoClass && p.name == "hover";
            });
            if (hasHover)
                m_hoverCompounds.push_back(&compound);
        }
        Entry entry { &selector, &rule, origin, order };
        // Compounds reached only through child/descendant combinators are
        // ancestors: their tag, id and classes must be in the ancestor filter.
        for (size_t i = selector.compounds.size() - 1; i > 0 && entry.ancestorHashCount < entry.ancestorHashes.size(); --i) {
            Combinator c = selector.compounds[i].combinator;
            if (c != Combinator::Child && c != Combinator::Descendant)
                break;
            for (const SimpleSelector& part : selector.compounds[i - 1].parts) {
                if (entry.ancestorHashCount >= entry.ancestorHashes.size())
                    break;
                if (part.type == SimpleSelector::Type::Id)
                    entry.ancestorHashes[entry.ancestorHashCount++] = selectorHash('#', part.name);
                else if (part.type == SimpleSelector::Type::Class)
                    entry.ancestorHashes[entry.ancestorHashCount++] = selectorHash('.', part.name);
                else if (part.type == SimpleSelector::Type::Tag && part.name != "*")
                    entry.ancestorHashes[entry.ancestorHashCount++] = selectorHash('t', part.name);
            }
        }
        const auto& rightmost = selector.compounds.back().parts;
        auto find = [&](SimpleSelector::Type type) {
            return std::find_if(rightmost.begin(), rightmost.end(), [&](const auto& s) { return s.type == type; });
        };
        // :hover, ::before etc. can't match yet: don't even index them.
        bool canMatch = std::none_of(selector.compounds.begin(), selector.compounds.end(), [](const auto& compound) {
            return std::any_of(compound.parts.begin(), compound.parts.end(), [](const auto& s) { return s.name == "never" && s.type == SimpleSelector::Type::PseudoClass; });
        });
        if (!canMatch)
            continue;

        if (auto id = find(SimpleSelector::Type::Id); id != rightmost.end())
            m_byId[id->name].push_back(entry);
        else if (auto cls = find(SimpleSelector::Type::Class); cls != rightmost.end())
            m_byClass[cls->name].push_back(entry);
        else if (auto tag = find(SimpleSelector::Type::Tag); tag != rightmost.end())
            m_byTag[tag->name].push_back(entry);
        else if (auto attribute = find(SimpleSelector::Type::Attribute); attribute != rightmost.end())
            m_byAttribute[attribute->name].push_back(entry);
        else
            m_universal.push_back(entry);
    }
}

ComputedStyle StyleResolver::computeStyle(const Element& element, const ComputedStyle* parent, std::string_view pseudo,
                                          PseudoMatches* pseudoMatched) const
{
    struct HoverScope { // makes :hover see this resolver's hovered elements
        const std::unordered_set<const Element*>* saved;
        explicit HoverScope(const std::unordered_set<const Element*>* h) : saved(t_hovered) { t_hovered = h; }
        ~HoverScope() { t_hovered = saved; }
    } hoverScope(&m_hovered);
    ComputedStyle computed;
    PropertyMap& style = computed.properties;
    if (parent) {
        parent->forEach([&](const std::string& name, const std::string& value) {
            if (isInherited(name))
                style.emplace(name, value);
        });
        computed.variables = parent->variables;
    }

    // Collect every declaration that applies, with its cascade priority.
    struct Match {
        const Declaration* declaration;
        int level; // UA < author < inline < author !important < inline !important < UA !important
        uint32_t specificity;
        size_t order;
    };
    std::vector<Match> found;

    auto consider = [&](const std::vector<Entry>& entries) {
        for (const Entry& entry : entries) {
            if (m_filter) { // quick "no" for descendant selectors
                bool possible = true;
                for (uint8_t k = 0; k < entry.ancestorHashCount && possible; ++k)
                    possible = m_filter->mayContain(entry.ancestorHashes[k]);
                if (!possible)
                    continue;
            }
            const std::string& entryPseudo = entry.selector->pseudoElement;
            if (entryPseudo != pseudo) {
                // While styling the element itself, note which ::before /
                // ::after rules apply, so we only style those that exist.
                if (pseudo.empty() && pseudoMatched && matches(*entry.selector, element)) {
                    if (entryPseudo == "before")
                        pseudoMatched->before = true;
                    else if (entryPseudo == "after")
                        pseudoMatched->after = true;
                }
                continue;
            }
            if (!matches(*entry.selector, element))
                continue;
            for (const Declaration& d : entry.rule->declarations) {
                int level = entry.origin == Origin::UserAgent ? (d.important ? 5 : 0) : (d.important ? 3 : 1);
                found.push_back({ &d, level, entry.selector->specificity, entry.order });
            }
        }
    };
    auto lookup = [&](const auto& map, const std::string& key) {
        if (auto it = map.find(key); it != map.end())
            consider(it->second);
    };

    if (const std::string* id = element.getAttribute("id"))
        lookup(m_byId, *id);
    for (const std::string& c : element.classList())
        lookup(m_byClass, c);
    lookup(m_byTag, element.tagName());
    if (!m_byAttribute.empty()) {
        for (const auto& attribute : element.attributes())
            lookup(m_byAttribute, attribute.name);
    }
    consider(m_universal);

    // Presentational hints: author level, but below every real rule.
    std::vector<Declaration> hints = pseudo.empty() ? presentationalHints(element) : std::vector<Declaration> {};
    for (const Declaration& d : hints)
        found.push_back({ &d, 1, 0, 0 });

    std::vector<Declaration> inlineDeclarations;
    if (const std::string* inlineStyle = pseudo.empty() ? element.getAttribute("style") : nullptr) {
        inlineDeclarations = parseDeclarations(*inlineStyle);
        for (const Declaration& d : inlineDeclarations)
            found.push_back({ &d, d.important ? 4 : 2, UINT32_MAX, SIZE_MAX });
    }

    std::stable_sort(found.begin(), found.end(), [](const Match& a, const Match& b) {
        if (a.level != b.level)
            return a.level < b.level;
        if (a.specificity != b.specificity)
            return a.specificity < b.specificity;
        return a.order < b.order;
    });
    std::shared_ptr<VariableScope> ownVariables;
    for (const Match& m : found) {
        const std::string& name = m.declaration->property;
        if (name.starts_with("--")) {
            if (!ownVariables) { // a new layer holding just this element's variables
                ownVariables = std::make_shared<VariableScope>();
                ownVariables->parent = computed.variables;
            }
            ownVariables->own[name] = m.declaration->value;
        } else {
            applyDeclaration(style, parent, name, m.declaration->value);
        }
    }
    if (ownVariables)
        computed.variables = std::move(ownVariables);

    // Animations that keep their end state (fill-mode forwards/both) and
    // finish show their final keyframe; Vireo doesn't animate.
    if (const std::string* names = computed.get("animation-name"); names && *names != "none" && !m_finalKeyframes.empty()) {
        auto split = [](const std::string& list) {
            std::vector<std::string> out;
            size_t start = 0;
            for (size_t comma = list.find(','); ; comma = list.find(',', start)) {
                std::string item = list.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
                item.erase(0, item.find_first_not_of(' '));
                item.erase(item.find_last_not_of(' ') + 1);
                out.push_back(item);
                if (comma == std::string::npos)
                    break;
                start = comma + 1;
            }
            return out;
        };
        auto nameList = split(*names);
        auto fillList = split(computed.get("animation-fill-mode") ? *computed.get("animation-fill-mode") : "none");
        auto countList = split(computed.get("animation-iteration-count") ? *computed.get("animation-iteration-count") : "1");
        for (size_t i = 0; i < nameList.size(); ++i) {
            const std::string& fill = fillList[i % fillList.size()];
            const std::string& count = countList[i % countList.size()];
            if ((fill != "forwards" && fill != "both") || count == "infinite")
                continue;
            if (auto it = m_finalKeyframes.find(nameList[i]); it != m_finalKeyframes.end()) {
                for (const Declaration& d : it->second)
                    applyDeclaration(style, parent, d.property, d.value);
            }
        }
    }

    for (auto& [name, value] : style) {
        if (value.find("var(") != std::string::npos)
            value = substituteVariables(value, computed.variables.get());
    }

    // font-size is computed to px so that "em" doesn't compound when inherited.
    double parentPx = 16;
    const std::string* parentFontSize = parent ? parent->get("font-size") : nullptr;
    if (parentFontSize)
        parentPx = resolveFontSize(*parentFontSize, 16);
    auto fontSize = style.find("font-size");
    bool ownFontSize = fontSize != style.end() && (!parentFontSize || *parentFontSize != fontSize->second);
    if (fontSize == style.end())
        style["font-size"] = formatPx(parentPx);
    else if (ownFontSize)
        fontSize->second = formatPx(resolveFontSize(fontSize->second, parentPx));
    // Split off the inherited properties, sharing the parent's map when
    // they're all the same (they usually are).
    PropertyMap own, inheritedValues;
    for (auto& [name, value] : style)
        (isInherited(name) ? inheritedValues : own).append(std::move(name), std::move(value));
    own.shrink();
    computed.properties = std::move(own);
    if (parent && parent->inherited && *parent->inherited == inheritedValues)
        computed.inherited = parent->inherited;
    else
        computed.inherited = internInherited(std::move(inheritedValues));
    return computed;
}

namespace {

// The text of a `content` value: strings, attr(), quotes. nullopt for
// none/normal (no box at all).
std::optional<std::string> generatedText(std::string_view value, const Element& element)
{
    std::string v(value);
    std::string trimmedLower = lowercase(v);
    while (!trimmedLower.empty() && trimmedLower.back() == ' ')
        trimmedLower.pop_back();
    if (trimmedLower.empty() || trimmedLower == "none" || trimmedLower == "normal")
        return std::nullopt;

    std::string out;
    size_t i = 0;
    while (i < v.size()) {
        char c = v[i];
        if (c == '"' || c == '\'') {
            // A string, with CSS escapes: \201C (hex code point) or \" etc.
            ++i;
            while (i < v.size() && v[i] != c) {
                if (v[i] == '\\' && i + 1 < v.size()) {
                    size_t start = ++i;
                    while (i < v.size() && i - start < 6 && std::isxdigit(static_cast<unsigned char>(v[i])))
                        ++i;
                    if (i > start) {
                        uint32_t cp = 0;
                        std::from_chars(v.data() + start, v.data() + i, cp, 16);
                        if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
                            cp = 0xFFFD;
                        appendCodePoint(out, cp);
                        if (i < v.size() && v[i] == ' ')
                            ++i; // one space after a hex escape belongs to it
                    } else if (v[i] != '\n') {
                        out += v[i++];
                    } else {
                        ++i;
                    }
                } else {
                    out += v[i++];
                }
            }
            ++i;
            continue;
        }
        std::string rest = lowercase(std::string_view(v).substr(i));
        if (rest.starts_with("attr(")) {
            size_t close = v.find(')', i);
            std::string name(trimView(std::string_view(v).substr(i + 5, close - i - 5)));
            if (const std::string* attribute = element.getAttribute(lowercase(name)))
                out += *attribute;
            i = close == std::string::npos ? v.size() : close + 1;
        } else if (rest.starts_with("open-quote")) {
            out += "\xE2\x80\x9C"; // “
            i += 10;
        } else if (rest.starts_with("close-quote")) {
            out += "\xE2\x80\x9D"; // ”
            i += 11;
        } else if (rest.starts_with("counter") || rest.starts_with("url(") || rest.starts_with("image(")) {
            // counters and images aren't supported: skip the whole function
            size_t close = v.find(')', i);
            i = close == std::string::npos ? v.size() : close + 1;
        } else {
            ++i; // separators, no-open-quote, ...
        }
    }
    return out;
}

} // namespace

std::unique_ptr<StyledNode> StyleResolver::generate(const Element& element, const ComputedStyle& elementStyle, std::string_view pseudo) const
{
    ComputedStyle style = computeStyle(element, &elementStyle, pseudo);
    const std::string* content = style.get("content");
    auto text = content ? generatedText(*content, element) : std::nullopt;
    const std::string* display = style.get("display");
    if (!text || (display && *display == "none"))
        return nullptr;

    // A synthetic element for the box, pointing back at the real element
    // (so a ::before inside a link is part of the link).
    auto box = std::make_unique<Element>("::" + std::string(pseudo));
    box->setParentWithoutAdopting(const_cast<Element*>(&element));
    auto styled = std::make_unique<StyledNode>();
    styled->node = box.get();
    styled->style = std::move(style);
    if (!text->empty()) {
        auto* textNode = box->appendChild(std::make_unique<dom::Text>(std::move(*text)));
        auto child = std::make_unique<StyledNode>();
        child->node = textNode;
        styled->children.push_back(std::move(child));
    }
    m_generated.push_back(std::move(box));
    return styled;
}

// Identical inherited sets (every link's, every <em>'s...) share one map.
std::shared_ptr<const PropertyMap> StyleResolver::internInherited(PropertyMap values) const
{
    size_t hash = values.size();
    for (const auto& [name, value] : values)
        hash = hash * 31 + std::hash<std::string> {}(name) * 7 + std::hash<std::string> {}(value);
    auto [first, last] = m_inheritedMaps.equal_range(hash);
    for (auto it = first; it != last; ++it) {
        if (*it->second == values)
            return it->second;
    }
    values.shrink();
    auto shared = std::make_shared<const PropertyMap>(std::move(values));
    m_inheritedMaps.emplace(hash, shared);
    return shared;
}

void StyleResolver::AncestorFilter::element(const dom::Element& e, int delta)
{
    add(selectorHash('t', e.tagName()), delta);
    if (const std::string* id = e.getAttribute("id"))
        add(selectorHash('#', *id), delta);
    for (const std::string& c : e.classList())
        add(selectorHash('.', c), delta);
}

std::unique_ptr<StyledNode> StyleResolver::build(const dom::Node& node, const ComputedStyle* parent) const
{
    auto styled = std::make_unique<StyledNode>();
    styled->node = &node;
    PseudoMatches pseudo;
    if (node.isElement()) {
        styled->style = computeStyle(static_cast<const Element&>(node), parent, {}, &pseudo);
        if (const std::string* display = styled->style.get("display"); display && *display == "none")
            return nullptr;
        // Replaced elements (images, inputs) have no ::before/::after.
        const std::string& tag = static_cast<const Element&>(node).tagName();
        if (tag == "img" || tag == "input" || tag == "textarea" || tag == "select" || tag == "svg" || tag == "iframe" || tag == "video")
            pseudo = {};
        if (pseudo.before) {
            if (auto before = generate(static_cast<const Element&>(node), styled->style, "before"))
                styled->children.push_back(std::move(before));
        }
    }

    // The children's ancestors now include this element.
    if (m_filter && node.isElement())
        m_filter->element(static_cast<const Element&>(node), 1);
    for (const auto& child : node.children()) {
        if (child->isElement()) {
            if (auto c = build(*child, &styled->style))
                styled->children.push_back(std::move(c));
        } else if (child->isText()) {
            auto text = std::make_unique<StyledNode>();
            text->node = child.get();
            styled->children.push_back(std::move(text));
        }
    }
    if (m_filter && node.isElement())
        m_filter->element(static_cast<const Element&>(node), -1);
    if (pseudo.after) {
        if (auto after = generate(static_cast<const Element&>(node), styled->style, "after"))
            styled->children.push_back(std::move(after));
    }
    return styled;
}

void StyleResolver::setHovered(const std::vector<const dom::Element*>& chain)
{
    m_hovered = std::unordered_set<const dom::Element*>(chain.begin(), chain.end());
}

bool StyleResolver::hoverMatters(const dom::Element& element) const
{
    // Some compound with :hover matches the element apart from the :hover.
    for (const CompoundSelector* compound : m_hoverCompounds) {
        bool all = std::all_of(compound->parts.begin(), compound->parts.end(), [&](const auto& part) {
            return (part.type == SimpleSelector::Type::PseudoClass && part.name == "hover") || matchesSimple(part, element);
        });
        if (all)
            return true;
    }
    return false;
}

namespace {

// Properties that only change how things are painted, not where.
bool affectsLayout(std::string_view name)
{
    static constexpr std::string_view paintOnly[] = {
        "color", "background-color", "background-image", "background-position", "background-repeat", "background-size",
        "background", "text-decoration", "text-decoration-line", "text-decoration-color", "opacity", "visibility",
        "border-top-color", "border-right-color", "border-bottom-color", "border-left-color", "outline", "outline-color",
        "box-shadow", "cursor", "fill", "stroke", "transition", "filter", "text-shadow", "z-index",
    };
    return std::find(std::begin(paintOnly), std::end(paintOnly), name) == std::end(paintOnly);
}

StyleResolver::Change compareStyles(const ComputedStyle& a, const ComputedStyle& b)
{
    using Change = StyleResolver::Change;
    Change change = Change::None;
    auto note = [&](std::string_view name) {
        change = std::max(change, affectsLayout(name) ? Change::Layout : Change::Paint);
    };
    a.forEach([&](const std::string& name, const std::string& value) {
        const std::string* other = b.get(name);
        if (!other || *other != value)
            note(name);
    });
    b.forEach([&](const std::string& name, const std::string&) {
        if (!a.get(name))
            note(name);
    });
    auto same = [](auto& self, const VariableScope* x, const VariableScope* y) -> bool {
        if (x == y)
            return true;
        return x && y && x->own == y->own && self(self, x->parent.get(), y->parent.get());
    };
    if (!same(same, a.variables.get(), b.variables.get()))
        change = std::max(change, Change::Paint); // var() results are already in the properties
    return change;
}

bool isGeneratedBox(const StyledNode& n, std::string_view which)
{
    return n.node->isElement() && static_cast<const Element&>(*n.node).tagName() == which;
}

} // namespace

StyleResolver::Change StyleResolver::restyle(StyledNode& node, const ComputedStyle* parent) const
{
    if (!node.node->isElement())
        return Change::None;
    const auto& element = static_cast<const Element&>(*node.node);
    PseudoMatches pseudo;
    ComputedStyle style = computeStyle(element, parent, {}, &pseudo);
    if (const std::string* display = style.get("display"); display && *display == "none")
        return Change::Structure; // the box disappears

    Change change = compareStyles(node.style, style);
    node.style = std::move(style);

    // ::before / ::after appearing or disappearing changes the tree.
    bool hadBefore = !node.children.empty() && isGeneratedBox(*node.children.front(), "::before");
    bool hadAfter = !node.children.empty() && isGeneratedBox(*node.children.back(), "::after");
    for (auto [which, had, wanted] : { std::tuple { "before", hadBefore, pseudo.before }, std::tuple { "after", hadAfter, pseudo.after } }) {
        size_t keep = m_generated.size();
        auto generated = wanted ? generate(element, node.style, which) : nullptr;
        if (static_cast<bool>(generated) != had)
            return Change::Structure;
        if (generated) {
            StyledNode& existing = std::string_view(which) == "before" ? *node.children.front() : *node.children.back();
            const std::string* oldContent = existing.style.get("content");
            const std::string* newContent = generated->style.get("content");
            if ((oldContent ? *oldContent : "") != (newContent ? *newContent : ""))
                return Change::Structure; // different generated text
            change = std::max(change, compareStyles(existing.style, generated->style));
            existing.style = std::move(generated->style);
            generated.reset();
            m_generated.resize(keep); // the throwaway element isn't needed
        }
    }

    for (auto& child : node.children) {
        if (child->node->isElement() && static_cast<const Element&>(*child->node).tagName().starts_with("::"))
            continue; // generated boxes were handled above
        change = std::max(change, restyle(*child, &node.style));
        if (change == Change::Structure)
            return change;
    }
    return change;
}

std::unique_ptr<StyledNode> StyleResolver::resolve(const dom::Document& document) const
{
    m_generated.clear();
    m_inheritedMaps.clear();
    const Element* root = document.documentElement();
    auto filter = std::make_unique<AncestorFilter>();
    m_filter = filter.get();
    auto styled = root ? build(*root, nullptr) : nullptr;
    m_filter = nullptr;
    return styled;
}

void dumpStyledTree(const StyledNode& node, std::ostream& out, const ComputedStyle* parent, int depth)
{
    std::string indent(static_cast<size_t>(depth) * 2, ' ');
    if (node.node->isText()) {
        const std::string& data = static_cast<const dom::Text*>(node.node)->data();
        if (data.find_first_not_of(" \t\n\r\f") == std::string::npos)
            return;
        std::string text;
        for (char c : data)
            text += (c == '\n' || c == '\t') ? ' ' : c;
        if (text.size() > 60)
            text = text.substr(0, 57) + "...";
        out << indent << '"' << text << "\"\n";
        return;
    }

    out << indent << '<' << static_cast<const Element*>(node.node)->tagName() << '>';
    std::vector<std::pair<std::string, std::string>> shown;
    node.style.forEach([&](const std::string& name, const std::string& value) {
        if (const std::string* inherited = parent ? parent->get(name) : nullptr; inherited && *inherited == value)
            return;
        shown.push_back({ name, value });
    });
    std::sort(shown.begin(), shown.end());
    for (const auto& [name, value] : shown)
        out << ' ' << name << ": " << value << ';';
    out << '\n';
    for (const auto& child : node.children)
        dumpStyledTree(*child, out, &node.style, depth + 1);
}

const char* defaultStylesheet()
{
    return R"CSS(
html, body, address, blockquote, center, dd, details, dialog, dir, div, dl, dt, fieldset, figcaption, figure,
footer, form, h1, h2, h3, h4, h5, h6, header, hgroup, hr, legend, listing, main, menu, nav, ol, p, plaintext,
pre, search, section, article, aside, summary, ul, xmp, optgroup { display: block }
head, script, style, title, meta, link, base, template, area, datalist, param, source, track, [hidden] { display: none }
li { display: list-item }
table { display: table; border-spacing: 2px; border-collapse: separate; text-indent: 0 }
caption { display: table-caption; text-align: center }
thead { display: table-header-group } tbody { display: table-row-group } tfoot { display: table-footer-group }
tr { display: table-row } col { display: table-column } colgroup { display: table-column-group }
td, th { display: table-cell; padding: 1px; vertical-align: inherit } th { font-weight: bold; text-align: center }
thead, tbody, tfoot, tr { vertical-align: middle }
table { box-sizing: border-box }
button, input, select, textarea, img, video, iframe { display: inline-block }
input, textarea, select, button { font-family: sans-serif; font-size: 13.333px; font-weight: normal; font-style: normal;
  color: black; line-height: normal; text-transform: none; text-indent: 0; text-align: start; letter-spacing: normal }
input, textarea { background-color: white; border: 1px solid #767676; padding: 1px 2px }
textarea { font-family: monospace; white-space: pre-wrap }
input[type=hidden] { display: none }
input[type=checkbox], input[type=radio] { border-style: none; padding: 0; background-color: transparent; margin: 3px 3px 3px 4px }
input[type=submit], input[type=reset], input[type=button], input[type=file], button, select {
  background-color: #efefef; border: 1px solid #767676; padding: 1px 6px; text-align: center }
select { padding: 1px 2px; text-align: start }
option, optgroup, datalist { display: none }

html { color: black; font-family: serif; font-size: medium; line-height: normal }
body { margin: 8px }
p, dl, pre, listing, xmp, plaintext { margin: 1em 0 }
blockquote, figure { margin: 1em 40px }
h1 { font-size: 2em; margin: 0.67em 0; font-weight: bold }
h2 { font-size: 1.5em; margin: 0.83em 0; font-weight: bold }
h3 { font-size: 1.17em; margin: 1em 0; font-weight: bold }
h4 { font-size: 1em; margin: 1.33em 0; font-weight: bold }
h5 { font-size: 0.83em; margin: 1.67em 0; font-weight: bold }
h6 { font-size: 0.67em; margin: 2.33em 0; font-weight: bold }
ul, ol, menu, dir { margin: 1em 0; padding-left: 40px }
ul, menu, dir { list-style-type: disc } ol { list-style-type: decimal }
ul ul, ol ul, ul ol, ol ol { margin-top: 0; margin-bottom: 0 }
ul ul, ol ul { list-style-type: circle }
dd { margin-left: 40px }
hr { margin: 0.5em auto; border: 1px inset gray }
fieldset { margin: 0 2px; padding: 0.35em 0.75em 0.625em; border: 2px groove gray }

b, strong, legend { font-weight: bold }
i, em, cite, var, dfn, address { font-style: italic }
pre, code, kbd, samp, tt, listing, xmp, plaintext { font-family: monospace }
pre, listing, xmp, plaintext { white-space: pre }
a:any-link { color: #0000ee; text-decoration: underline; cursor: pointer }
u, ins { text-decoration: underline }
s, strike, del { text-decoration: line-through }
small { font-size: smaller } big { font-size: larger }
sub { vertical-align: sub; font-size: smaller } sup { vertical-align: super; font-size: smaller }
center { text-align: -webkit-center }
mark { background-color: yellow; color: black }
)CSS";
}

} // namespace talon::css
