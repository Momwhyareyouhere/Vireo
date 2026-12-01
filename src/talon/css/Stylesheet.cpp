#include "talon/css/Stylesheet.h"

#include "talon/css/Length.h"

#include <algorithm>
#include <charconv>

namespace talon::css {

namespace {

bool isWhitespace(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; }
bool isIdentChar(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_'
        || static_cast<unsigned char>(c) >= 0x80;
}

std::string_view trim(std::string_view s)
{
    while (!s.empty() && isWhitespace(s.front()))
        s.remove_prefix(1);
    while (!s.empty() && isWhitespace(s.back()))
        s.remove_suffix(1);
    return s;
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

std::string stripComments(std::string_view css)
{
    std::string out;
    out.reserve(css.size());
    char quote = 0;
    for (size_t i = 0; i < css.size(); ++i) {
        char c = css[i];
        if (quote) {
            out += c;
            if (c == '\\' && i + 1 < css.size())
                out += css[++i];
            else if (c == quote)
                quote = 0;
            continue;
        }
        if (c == '"' || c == '\'') {
            quote = c;
        } else if (c == '/' && i + 1 < css.size() && css[i + 1] == '*') {
            size_t end = css.find("*/", i + 2);
            if (end == std::string_view::npos)
                break;
            i = end + 1;
            out += ' ';
            continue;
        }
        out += c;
    }
    return out;
}

// Position of the first char from `targets` outside strings and (), [], {}.
size_t findTopLevel(std::string_view s, size_t pos, std::string_view targets)
{
    int depth = 0;
    char quote = 0;
    for (size_t i = pos; i < s.size(); ++i) {
        char c = s[i];
        if (quote) {
            if (c == '\\')
                ++i;
            else if (c == quote)
                quote = 0;
            continue;
        }
        if (c == '"' || c == '\'') {
            quote = c;
            continue;
        }
        if (depth == 0 && targets.find(c) != std::string_view::npos)
            return i;
        if (c == '(' || c == '[' || c == '{')
            ++depth;
        else if ((c == ')' || c == ']' || c == '}') && depth > 0)
            --depth;
    }
    return std::string_view::npos;
}

std::vector<std::string_view> splitTopLevel(std::string_view s, char separator)
{
    std::vector<std::string_view> parts;
    size_t pos = 0;
    for (;;) {
        size_t end = findTopLevel(s, pos, std::string_view(&separator, 1));
        parts.push_back(trim(s.substr(pos, end == std::string_view::npos ? std::string_view::npos : end - pos)));
        if (end == std::string_view::npos)
            return parts;
        pos = end + 1;
    }
}

std::string readIdent(std::string_view text, size_t& pos)
{
    std::string out;
    while (pos < text.size()) {
        char c = text[pos];
        if (c == '\\' && pos + 1 < text.size()) {
            out += text[pos + 1];
            pos += 2;
        } else if (isIdentChar(c)) {
            out += c;
            ++pos;
        } else {
            break;
        }
    }
    return out;
}

// A length in a media query, in px (em and rem are 16px there; calc() works).
std::optional<double> mediaLength(std::string_view text, int viewportWidth, int viewportHeight)
{
    LengthContext context;
    context.viewportWidth = static_cast<float>(viewportWidth);
    context.viewportHeight = static_cast<float>(viewportHeight);
    auto px = resolveLength(trim(text), context);
    return px ? std::optional<double>(*px) : std::nullopt;
}

bool compare(double a, std::string_view op, double b)
{
    if (op == "<=") return a <= b;
    if (op == ">=") return a >= b;
    if (op == "<") return a < b;
    if (op == ">") return a > b;
    return a == b;
}

// One "(feature)" of a media query, for a desktop screen of the given size
// with a mouse and a light color scheme.
bool mediaFeatureApplies(std::string_view feature, int viewportWidth, int viewportHeight)
{
    std::string f = lowercase(trim(feature));
    auto sizeOf = [&](std::string_view name) -> std::optional<double> {
        if (name == "width") return viewportWidth;
        if (name == "height") return viewportHeight;
        return std::nullopt;
    };

    // Range syntax: "width >= 600px", "600px < width", "400px <= width <= 700px"
    size_t opPos = f.find_first_of("<>=");
    if (opPos != std::string::npos && f.find(':') == std::string::npos) {
        std::vector<std::string_view> terms;
        std::vector<std::string_view> ops;
        std::string_view rest = f;
        while (true) {
            size_t p = rest.find_first_of("<>=");
            if (p == std::string_view::npos) {
                terms.push_back(trim(rest));
                break;
            }
            terms.push_back(trim(rest.substr(0, p)));
            size_t len = (p + 1 < rest.size() && rest[p + 1] == '=') ? 2 : 1;
            ops.push_back(rest.substr(p, len));
            rest = rest.substr(p + len);
        }
        if (terms.size() != ops.size() + 1)
            return true;
        for (size_t i = 0; i < ops.size(); ++i) {
            auto leftSize = sizeOf(terms[i]);
            auto rightSize = sizeOf(terms[i + 1]);
            std::optional<double> a = leftSize ? leftSize : mediaLength(terms[i], viewportWidth, viewportHeight);
            std::optional<double> b = rightSize ? rightSize : mediaLength(terms[i + 1], viewportWidth, viewportHeight);
            if (!leftSize && !rightSize)
                return true; // a feature we don't evaluate (e.g. aspect-ratio)
            if (!a || !b)
                return false; // a size we can't read: safer not to apply the rule
            if (!compare(*a, ops[i], *b))
                return false;
        }
        return true;
    }

    size_t colon = f.find(':');
    std::string_view name = trim(std::string_view(f).substr(0, colon));
    std::string_view value = colon == std::string::npos ? std::string_view {} : trim(std::string_view(f).substr(colon + 1));
    for (std::string_view prefix : { "min-", "max-" }) {
        if (name.starts_with(prefix)) {
            auto size = sizeOf(name.substr(4));
            if (!size)
                continue;
            auto limit = mediaLength(value, viewportWidth, viewportHeight);
            if (!limit)
                return false; // a size we can't read: safer not to apply the rule
            return prefix == "min-" ? *size >= *limit : *size <= *limit;
        }
    }
    if (name == "prefers-color-scheme")
        return value != "dark";
    if (name == "prefers-reduced-motion")
        return value != "no-preference"; // Vireo doesn't animate: honestly "reduce"
    if (name == "prefers-contrast")
        return value.empty() || value == "no-preference";
    if (name == "orientation")
        return value == (viewportWidth >= viewportHeight ? "landscape" : "portrait");
    if (name == "hover" || name == "any-hover")
        return value.empty() || value == "hover";
    if (name == "pointer" || name == "any-pointer")
        return value.empty() || value == "fine";
    if (name == "forced-colors" || name == "inverted-colors")
        return value == "none";
    return true;
}

// Evaluates a media query list ("screen and (width >= 600px), print").
bool mediaApplies(std::string_view query, int viewportWidth)
{
    constexpr int viewportHeight = 720;
    query = trim(query);
    if (query.empty())
        return true;
    for (std::string_view part : splitTopLevel(query, ',')) {
        std::string q = lowercase(part);
        bool negated = q.starts_with("not ");
        bool applies = q.find("print") == std::string::npos && q.find("speech") == std::string::npos;
        for (size_t open = q.find('('); applies && open != std::string::npos; open = q.find('(', open + 1)) {
            size_t close = findTopLevel(q, open + 1, ")");
            if (close == std::string::npos)
                break;
            applies = mediaFeatureApplies(std::string_view(q).substr(open + 1, close - open - 1), viewportWidth, viewportHeight);
            open = close;
        }
        if (negated)
            applies = !applies;
        if (applies)
            return true;
    }
    return false;
}

bool isOneOf(std::string_view name, std::initializer_list<std::string_view> list)
{
    return std::find(list.begin(), list.end(), name) != list.end();
}

// A pseudo-class that is valid but never matches yet (dynamic state,
// pseudo-elements, functions we don't implement).
SimpleSelector neverMatches()
{
    return { SimpleSelector::Type::PseudoClass, "never", {}, {}, {} };
}

bool parseCompound(std::string_view text, size_t& pos, std::vector<SimpleSelector>& parts);

bool parsePseudo(std::string_view text, size_t& pos, std::vector<SimpleSelector>& parts)
{
    ++pos; // ':'
    bool isElement = pos < text.size() && text[pos] == ':';
    if (isElement)
        ++pos;
    std::string name = lowercase(readIdent(text, pos));
    if (name.empty())
        return false;

    if (pos < text.size() && text[pos] == '(') {
        size_t close = findTopLevel(text, pos + 1, ")");
        if (close == std::string_view::npos)
            return false;
        std::string_view argument = trim(text.substr(pos + 1, close - pos - 1));
        pos = close + 1;
        if (name == "not" && !isElement) {
            SimpleSelector notSelector { SimpleSelector::Type::PseudoClass, "not", {}, {}, {} };
            size_t p = 0;
            if (!parseCompound(argument, p, notSelector.argument) || p != argument.size())
                return false;
            parts.push_back(std::move(notSelector));
            return true;
        }
        if (isOneOf(name, { "is", "where", "has", "nth-child", "nth-last-child", "nth-of-type", "nth-last-of-type", "lang", "dir" })) {
            parts.push_back(neverMatches());
            return true;
        }
        return false;
    }

    static constexpr std::initializer_list<std::string_view> pseudoElements {
        "before", "after", "first-line", "first-letter", "marker", "placeholder", "selection", "backdrop", "file-selector-button"
    };
    // ::before and ::after (also the old single-colon :before) generate
    // content; parseSelector turns them into Selector::pseudoElement.
    if (name == "before" || name == "after") {
        parts.push_back({ SimpleSelector::Type::PseudoClass, "::" + name, {}, {}, {} });
        return true;
    }
    if (isElement) {
        if (!isOneOf(name, pseudoElements) && !name.starts_with("-webkit-") && !name.starts_with("-moz-"))
            return false;
        parts.push_back(neverMatches());
        return true;
    }

    if (isOneOf(name, { "first-child", "last-child", "only-child", "root", "empty", "link", "any-link", "hover" })) {
        parts.push_back({ SimpleSelector::Type::PseudoClass, name, {}, {}, {} });
        return true;
    }
    if (isOneOf(name, pseudoElements)
        || isOneOf(name, { "active", "focus", "focus-within", "focus-visible", "visited", "target", "checked",
                           "disabled", "enabled", "required", "optional", "valid", "invalid", "placeholder-shown",
                           "default", "indeterminate", "read-only", "read-write", "first-of-type", "last-of-type",
                           "only-of-type", "defined", "fullscreen", "modal", "open", "popover-open" })) {
        parts.push_back(neverMatches());
        return true;
    }
    return false;
}

bool parseAttribute(std::string_view inner, SimpleSelector& out)
{
    inner = trim(inner);
    size_t pos = 0;
    out.type = SimpleSelector::Type::Attribute;
    out.name = lowercase(readIdent(inner, pos));
    if (out.name.empty())
        return false;
    while (pos < inner.size() && isWhitespace(inner[pos]))
        ++pos;
    if (pos == inner.size())
        return true; // [name]

    if (inner[pos] == '=') {
        out.op = "=";
        ++pos;
    } else if (pos + 1 < inner.size() && inner[pos + 1] == '=' && std::string_view("~^$*|").find(inner[pos]) != std::string_view::npos) {
        out.op = std::string(inner.substr(pos, 2));
        pos += 2;
    } else {
        return false;
    }
    while (pos < inner.size() && isWhitespace(inner[pos]))
        ++pos;

    if (pos < inner.size() && (inner[pos] == '"' || inner[pos] == '\'')) {
        size_t close = inner.find(inner[pos], pos + 1);
        if (close == std::string_view::npos)
            return false;
        out.value = std::string(inner.substr(pos + 1, close - pos - 1));
    } else {
        out.value = readIdent(inner, pos);
    }
    return true; // a trailing " i" / " s" flag is ignored
}

bool parseCompound(std::string_view text, size_t& pos, std::vector<SimpleSelector>& parts)
{
    size_t start = pos;
    while (pos < text.size()) {
        char c = text[pos];
        if (isWhitespace(c) || c == '>' || c == '+' || c == '~')
            break;

        if (c == '*') {
            parts.push_back({});
            ++pos;
        } else if (c == '#' || c == '.') {
            ++pos;
            std::string name = readIdent(text, pos);
            if (name.empty())
                return false;
            auto type = c == '#' ? SimpleSelector::Type::Id : SimpleSelector::Type::Class;
            parts.push_back({ type, std::move(name), {}, {}, {} });
        } else if (c == '[') {
            size_t close = findTopLevel(text, pos + 1, "]");
            if (close == std::string_view::npos)
                return false;
            SimpleSelector attribute;
            if (!parseAttribute(text.substr(pos + 1, close - pos - 1), attribute))
                return false;
            parts.push_back(std::move(attribute));
            pos = close + 1;
        } else if (c == ':') {
            if (!parsePseudo(text, pos, parts))
                return false;
        } else if (isIdentChar(c) && pos == start) {
            parts.push_back({ SimpleSelector::Type::Tag, lowercase(readIdent(text, pos)), {}, {}, {} });
        } else {
            return false;
        }
    }
    return pos > start;
}

void specificityOf(const std::vector<SimpleSelector>& parts, uint32_t& ids, uint32_t& classes, uint32_t& tags)
{
    for (const auto& part : parts) {
        switch (part.type) {
        case SimpleSelector::Type::Id: ++ids; break;
        case SimpleSelector::Type::Class:
        case SimpleSelector::Type::Attribute: ++classes; break;
        case SimpleSelector::Type::Tag: ++tags; break;
        case SimpleSelector::Type::PseudoClass:
            if (part.name == "not")
                specificityOf(part.argument, ids, classes, tags);
            else
                ++classes;
            break;
        case SimpleSelector::Type::Universal: break;
        }
    }
}

// @font-face { font-family: X; src: url(a.woff2) format("woff2"), ...;
// font-weight: 100 900; font-style: italic; unicode-range: U+0000-00FF }
std::optional<FontFace> parseFontFace(std::string_view block)
{
    FontFace face;
    auto weight = [](std::string_view w) {
        std::string v = lowercase(trim(w));
        if (v == "bold")
            return 700;
        if (v == "normal" || v.empty())
            return 400;
        int n = 400;
        std::from_chars(v.data(), v.data() + v.size(), n);
        return std::clamp(n, 1, 1000);
    };
    for (const Declaration& d : parseDeclarations(block)) {
        if (d.property == "font-family") {
            std::string_view f = trim(d.value);
            if (f.size() >= 2 && (f.front() == '"' || f.front() == '\''))
                f = f.substr(1, f.size() - 2);
            face.family = std::string(f);
        } else if (d.property == "src") {
            for (std::string_view source : splitTopLevel(d.value, ',')) {
                std::string lower = lowercase(source);
                if (lower.find("url(") == std::string::npos)
                    continue; // local(): not used
                size_t format = lower.find("format(");
                if (format != std::string::npos) {
                    std::string_view kind = std::string_view(lower).substr(format + 7);
                    bool readable = (kind.find("woff") != std::string_view::npos || kind.find("truetype") != std::string_view::npos
                                     || kind.find("opentype") != std::string_view::npos)
                        && kind.find("embedded") == std::string_view::npos;
                    if (!readable)
                        continue; // embedded-opentype (EOT), svg
                }
                size_t start = lower.find("url(");
                size_t close = findTopLevel(source, start + 4, ")");
                if (close == std::string_view::npos)
                    continue;
                if (auto url = cssUrl(trim(source.substr(start, close - start + 1)))) {
                    if (!lowercase(*url).ends_with(".eot") && !lowercase(*url).ends_with(".svg"))
                        face.sources.push_back(*url);
                }
            }
        } else if (d.property == "font-weight") {
            std::vector<std::string_view> parts;
            for (std::string_view part : splitTopLevel(trim(d.value), ' ')) {
                if (!trim(part).empty())
                    parts.push_back(trim(part));
            }
            if (!parts.empty()) {
                face.minWeight = weight(parts[0]);
                face.maxWeight = parts.size() > 1 ? weight(parts[1]) : face.minWeight;
            }
        } else if (d.property == "font-style") {
            std::string v = lowercase(trim(d.value));
            face.italic = v.starts_with("italic") || v.starts_with("oblique");
        } else if (d.property == "unicode-range") {
            // Does some range include 'a' (U+0061)?
            face.coversLatin = false;
            for (std::string_view range : splitTopLevel(d.value, ',')) {
                std::string r = lowercase(trim(range));
                if (!r.starts_with("u+"))
                    continue;
                r = r.substr(2);
                uint32_t low = 0, high = 0;
                size_t dash = r.find('-');
                std::string first = r.substr(0, dash), second = dash == std::string::npos ? first : r.substr(dash + 1);
                if (first.find('?') != std::string::npos) { // U+00??
                    second = first;
                    std::replace(first.begin(), first.end(), '?', '0');
                    std::replace(second.begin(), second.end(), '?', 'f');
                }
                std::from_chars(first.data(), first.data() + first.size(), low, 16);
                std::from_chars(second.data(), second.data() + second.size(), high, 16);
                face.coversLatin = face.coversLatin || (low <= 0x61 && 0x61 <= high);
            }
        }
    }
    if (face.family.empty() || face.sources.empty())
        return std::nullopt;
    return face;
}

void parseRules(std::string_view css, int viewportWidth, Stylesheet& sheet)
{
    size_t pos = 0;
    while (pos < css.size()) {
        while (pos < css.size() && isWhitespace(css[pos]))
            ++pos;
        if (pos >= css.size())
            break;

        size_t open = findTopLevel(css, pos, css[pos] == '@' ? "{;" : "{");
        if (open == std::string_view::npos)
            break;
        std::string_view prelude = trim(css.substr(pos, open - pos));
        if (css[open] == ';') { // @import, @charset, ...
            pos = open + 1;
            continue;
        }
        size_t close = findTopLevel(css, open + 1, "}");
        size_t blockEnd = close == std::string_view::npos ? css.size() : close;
        std::string_view block = css.substr(open + 1, blockEnd - open - 1);
        pos = close == std::string_view::npos ? css.size() : close + 1;

        if (prelude.starts_with('@')) {
            size_t i = 1;
            std::string name = lowercase(readIdent(prelude, i));
            if (name == "keyframes" || name == "-webkit-keyframes") {
                std::string_view animation = trim(prelude.substr(i));
                if (animation.size() >= 2 && (animation.front() == '"' || animation.front() == '\''))
                    animation = animation.substr(1, animation.size() - 2);
                // Keyframe blocks: "from { ... } 50% { ... } to { ... }"
                std::vector<Declaration> final;
                size_t k = 0;
                while (k < block.size()) {
                    size_t frameOpen = findTopLevel(block, k, "{");
                    if (frameOpen == std::string_view::npos)
                        break;
                    size_t frameClose = findTopLevel(block, frameOpen + 1, "}");
                    if (frameClose == std::string_view::npos)
                        frameClose = block.size();
                    bool isFinal = false;
                    for (std::string_view offset : splitTopLevel(block.substr(k, frameOpen - k), ','))
                        isFinal = isFinal || lowercase(offset) == "to" || offset == "100%";
                    if (isFinal) {
                        for (auto& d : parseDeclarations(block.substr(frameOpen + 1, frameClose - frameOpen - 1)))
                            final.push_back(std::move(d));
                    }
                    k = frameClose + 1;
                }
                sheet.finalKeyframes[std::string(animation)] = std::move(final);
                continue;
            }
            if (name == "font-face") {
                if (auto face = parseFontFace(block))
                    sheet.fontFaces.push_back(std::move(*face));
                continue;
            }
            bool include = (name == "media" && mediaApplies(prelude.substr(i), viewportWidth))
                || name == "supports" || name == "layer";
            if (include)
                parseRules(block, viewportWidth, sheet);
            continue;
        }

        Rule rule;
        bool valid = true;
        for (std::string_view text : splitTopLevel(prelude, ',')) {
            auto selector = parseSelector(text);
            if (!selector) {
                valid = false; // one bad selector invalidates the whole rule
                break;
            }
            rule.selectors.push_back(std::move(*selector));
        }
        if (!valid)
            continue;
        rule.declarations = parseDeclarations(block);
        if (!rule.declarations.empty())
            sheet.rules.push_back(std::move(rule));
    }
}

} // namespace

std::optional<Selector> parseSelector(std::string_view text)
{
    text = trim(text);
    Selector selector;
    Combinator pending = Combinator::None;
    size_t pos = 0;

    while (pos < text.size()) {
        bool sawWhitespace = false;
        while (pos < text.size() && isWhitespace(text[pos])) {
            ++pos;
            sawWhitespace = true;
        }
        if (pos >= text.size())
            break;

        char c = text[pos];
        if (c == '>' || c == '+' || c == '~') {
            if (selector.compounds.empty() || pending != Combinator::None)
                return std::nullopt;
            pending = c == '>' ? Combinator::Child : c == '+' ? Combinator::NextSibling : Combinator::SubsequentSibling;
            ++pos;
            continue;
        }
        if (sawWhitespace && !selector.compounds.empty() && pending == Combinator::None)
            pending = Combinator::Descendant;

        CompoundSelector compound;
        compound.combinator = pending;
        if (!parseCompound(text, pos, compound.parts))
            return std::nullopt;
        selector.compounds.push_back(std::move(compound));
        pending = Combinator::None;
    }

    if (selector.compounds.empty() || pending != Combinator::None)
        return std::nullopt;

    // Pull ::before/::after out of the selector; only the last compound may have one.
    for (size_t i = 0; i < selector.compounds.size(); ++i) {
        auto& parts = selector.compounds[i].parts;
        bool misplaced = false;
        for (auto it = parts.begin(); it != parts.end();) {
            if (it->type == SimpleSelector::Type::PseudoClass && it->name.starts_with("::")) {
                if (i + 1 == selector.compounds.size() && selector.pseudoElement.empty())
                    selector.pseudoElement = it->name.substr(2);
                else
                    misplaced = true;
                it = parts.erase(it);
            } else {
                ++it;
            }
        }
        if (misplaced) // e.g. "p::before span": can never match
            parts.push_back(neverMatches());
        if (parts.empty())
            parts.push_back({}); // "::before" alone means "*::before"
    }

    uint32_t ids = 0, classes = 0, tags = 0;
    for (const auto& compound : selector.compounds)
        specificityOf(compound.parts, ids, classes, tags);
    if (!selector.pseudoElement.empty())
        ++tags; // a pseudo-element counts like a type selector
    selector.specificity = (std::min(ids, 1023u) << 20) | (std::min(classes, 1023u) << 10) | std::min(tags, 1023u);
    return selector;
}

std::vector<Declaration> parseDeclarations(std::string_view block)
{
    std::vector<Declaration> declarations;
    for (std::string_view item : splitTopLevel(block, ';')) {
        size_t colon = item.find(':');
        if (colon == std::string_view::npos)
            continue;
        // Property names are case-insensitive, but custom properties
        // (--myColor) are case-sensitive.
        std::string_view rawName = trim(item.substr(0, colon));
        std::string name = rawName.starts_with("--") ? std::string(rawName) : lowercase(rawName);
        if (name.empty() || !std::all_of(name.begin(), name.end(), isIdentChar))
            continue;

        std::string_view value = trim(item.substr(colon + 1));
        bool important = false;
        if (size_t bang = value.rfind('!'); bang != std::string_view::npos
            && lowercase(trim(value.substr(bang + 1))) == "important") {
            important = true;
            value = trim(value.substr(0, bang));
        }
        if (value.empty())
            continue;
        declarations.push_back({ std::move(name), std::string(value), important });
    }
    return declarations;
}

Stylesheet parseStylesheet(std::string_view css, int viewportWidth)
{
    Stylesheet sheet;
    std::string clean = stripComments(css);
    parseRules(clean, viewportWidth, sheet);
    return sheet;
}

std::optional<std::string> cssUrl(std::string_view value)
{
    value = trim(value);
    if (value.size() < 5 || lowercase(value.substr(0, 4)) != "url(" || value.back() != ')')
        return std::nullopt;
    std::string_view inside = trim(value.substr(4, value.size() - 5));
    if (inside.size() >= 2 && (inside.front() == '"' || inside.front() == '\'') && inside.back() == inside.front())
        inside = inside.substr(1, inside.size() - 2);
    return std::string(inside);
}

void rewriteUrls(Stylesheet& sheet, const std::function<std::string(std::string_view)>& resolve)
{
    for (FontFace& face : sheet.fontFaces) {
        for (std::string& source : face.sources)
            source = resolve(source);
    }
    for (Rule& rule : sheet.rules) {
        for (Declaration& d : rule.declarations) {
            std::string& v = d.value;
            for (size_t pos = lowercase(v).find("url("); pos != std::string::npos; pos = lowercase(v).find("url(", pos + 1)) {
                size_t close = findTopLevel(v, pos + 4, ")");
                if (close == std::string::npos)
                    break;
                auto url = cssUrl(std::string_view(v).substr(pos, close - pos + 1));
                if (!url)
                    break;
                std::string replacement = "url(\"" + resolve(*url) + "\")";
                v.replace(pos, close - pos + 1, replacement);
                pos += replacement.size() - 1;
            }
        }
    }
}

bool mediaQueryMatches(std::string_view query, int viewportWidth) { return mediaApplies(query, viewportWidth); }

} // namespace talon::css
