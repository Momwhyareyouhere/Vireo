// Regular expressions: a backtracking matcher over UTF-16 text, and the
// RegExp built-in (exec, test, and what String's match/replace/split/search
// call).

#include <algorithm>
#include <deque>

#include "talon/js/Builtins.h"

namespace talon::js {

using builtins::arg;

namespace {

// ---------------------------------------------------------------------------
// Pattern syntax tree
// ---------------------------------------------------------------------------

struct RNode {
    enum class Kind { Empty, Char, Any, Class, Start, End, WordBoundary, NotWordBoundary, Group, Backref, Look, Alt, Seq, Repeat };
    Kind kind = Kind::Empty;
    char32_t ch = 0;
    std::vector<std::pair<char32_t, char32_t>> ranges; // Class
    bool negate = false;                                // Class, Look
    bool behind = false;                                // Look
    int group = -1;                                     // Group (capturing), Backref
    int min = 0, max = 0;                               // Repeat
    bool greedy = true;
    std::vector<RNode*> kids;
};

struct Compiled {
    std::deque<RNode> nodes;
    RNode* root = nullptr;
    int groups = 0; // capturing groups, not counting the whole match
    std::vector<std::pair<std::string, int>> names;
    bool global = false, ignoreCase = false, multiline = false, dotAll = false, unicode = false, sticky = false;
};

struct PatternError {
    std::string message;
};

char32_t fold(char32_t c)
{
    if ((c >= 'A' && c <= 'Z') || (c >= 0xC0 && c <= 0xDE && c != 0xD7) || (c >= 0x391 && c <= 0x3A9) || (c >= 0x410 && c <= 0x42F))
        return c + 0x20;
    if (c >= 0x400 && c <= 0x40F)
        return c + 0x50;
    return c;
}

bool isLineTerminator(char32_t c) { return c == '\n' || c == '\r' || c == 0x2028 || c == 0x2029; }
bool isWordChar(char32_t c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; }

void addSpaceRanges(std::vector<std::pair<char32_t, char32_t>>& r)
{
    for (auto range : { std::pair<char32_t, char32_t> { 9, 13 }, { 32, 32 }, { 0xA0, 0xA0 }, { 0x1680, 0x1680 }, { 0x2000, 0x200A }, { 0x2028, 0x2029 },
                        { 0x202F, 0x202F }, { 0x205F, 0x205F }, { 0x3000, 0x3000 }, { 0xFEFF, 0xFEFF } })
        r.push_back(range);
}

// The complement of a set of ranges (for \D, \W, \S inside classes).
std::vector<std::pair<char32_t, char32_t>> complement(std::vector<std::pair<char32_t, char32_t>> r)
{
    std::sort(r.begin(), r.end());
    std::vector<std::pair<char32_t, char32_t>> out;
    char32_t next = 0;
    for (auto [a, b] : r) {
        if (a > next)
            out.push_back({ next, a - 1 });
        next = std::max(next, static_cast<char32_t>(b + 1));
    }
    if (next <= 0x10FFFF)
        out.push_back({ next, 0x10FFFF });
    return out;
}

class PatternParser {
public:
    PatternParser(Compiled& c, std::u16string pattern) : m_c(c), m_p(std::move(pattern))
    {
        // Count groups first so \N escapes know which are backreferences.
        for (size_t i = 0; i < m_p.size(); ++i) {
            if (m_p[i] == '\\') {
                ++i;
            } else if (m_p[i] == '[') {
                while (i < m_p.size() && m_p[i] != ']') {
                    if (m_p[i] == '\\')
                        ++i;
                    ++i;
                }
            } else if (m_p[i] == '(' && (i + 1 >= m_p.size() || m_p[i + 1] != '?' || (i + 2 < m_p.size() && m_p[i + 2] == '<' && i + 3 < m_p.size() && m_p[i + 3] != '=' && m_p[i + 3] != '!'))) {
                ++m_totalGroups;
            }
        }
    }

    RNode* parse()
    {
        RNode* n = disjunction();
        if (m_i < m_p.size())
            throw PatternError { m_p[m_i] == ')' ? "Unmatched ')'" : "Unexpected character" };
        return n;
    }

private:
    RNode* make(RNode::Kind k)
    {
        RNode& n = m_c.nodes.emplace_back();
        n.kind = k;
        return &n;
    }
    bool more() const { return m_i < m_p.size(); }
    char16_t peek() const { return m_p[m_i]; }

    RNode* disjunction()
    {
        RNode* first = alternative();
        if (!more() || peek() != '|')
            return first;
        RNode* alt = make(RNode::Kind::Alt);
        alt->kids.push_back(first);
        while (more() && peek() == '|') {
            ++m_i;
            alt->kids.push_back(alternative());
        }
        return alt;
    }

    RNode* alternative()
    {
        RNode* seq = make(RNode::Kind::Seq);
        while (more() && peek() != '|' && peek() != ')') {
            RNode* t = term();
            if (t)
                seq->kids.push_back(t);
        }
        return seq;
    }

    RNode* term()
    {
        char16_t c = peek();
        if (c == '^') {
            ++m_i;
            return make(RNode::Kind::Start);
        }
        if (c == '$') {
            ++m_i;
            return make(RNode::Kind::End);
        }
        if (c == '\\' && m_i + 1 < m_p.size() && (m_p[m_i + 1] == 'b' || m_p[m_i + 1] == 'B')) {
            m_i += 2;
            return make(m_p[m_i - 1] == 'b' ? RNode::Kind::WordBoundary : RNode::Kind::NotWordBoundary);
        }
        if (c == '(' && (m_p.compare(m_i, 3, u"(?=") == 0 || m_p.compare(m_i, 3, u"(?!") == 0 || m_p.compare(m_i, 4, u"(?<=") == 0
                         || m_p.compare(m_i, 4, u"(?<!") == 0)) {
            RNode* look = make(RNode::Kind::Look);
            look->behind = m_p[m_i + 2] == '<';
            m_i += look->behind ? 3 : 2;
            look->negate = m_p[m_i] == '!';
            ++m_i;
            look->kids.push_back(disjunction());
            expect(')');
            // Lookaheads can be quantified in old code; lookbehinds can't.
            return quantifier(look);
        }
        return quantifier(atom());
    }

    void expect(char16_t c)
    {
        if (!more() || peek() != c)
            throw PatternError { std::string("Missing '") + static_cast<char>(c) + "'" };
        ++m_i;
    }

    int number()
    {
        int n = 0;
        bool any = false;
        while (more() && peek() >= '0' && peek() <= '9') {
            n = std::min(n * 10 + (peek() - '0'), 1000000);
            ++m_i;
            any = true;
        }
        return any ? n : -1;
    }

    RNode* quantifier(RNode* atom)
    {
        if (!more())
            return atom;
        int min, max;
        size_t save = m_i;
        char16_t c = peek();
        if (c == '*') {
            min = 0;
            max = -1;
            ++m_i;
        } else if (c == '+') {
            min = 1;
            max = -1;
            ++m_i;
        } else if (c == '?') {
            min = 0;
            max = 1;
            ++m_i;
        } else if (c == '{') {
            ++m_i;
            min = number();
            if (min < 0) {
                m_i = save; // a literal "{"
                return atom;
            }
            max = min;
            if (more() && peek() == ',') {
                ++m_i;
                max = number();
            }
            if (!more() || peek() != '}') {
                m_i = save;
                return atom;
            }
            ++m_i;
            if (max >= 0 && max < min)
                throw PatternError { "numbers out of order in {} quantifier" };
        } else {
            return atom;
        }
        RNode* r = make(RNode::Kind::Repeat);
        r->min = min;
        r->max = max;
        if (more() && peek() == '?') {
            r->greedy = false;
            ++m_i;
        }
        r->kids.push_back(atom);
        return r;
    }

    char32_t codePointAt()
    {
        char32_t c = m_p[m_i++];
        if (c >= 0xD800 && c <= 0xDBFF && more() && peek() >= 0xDC00 && peek() <= 0xDFFF)
            c = 0x10000 + ((c - 0xD800) << 10) + (m_p[m_i++] - 0xDC00);
        return c;
    }

    int hexDigits(int count)
    {
        int v = 0;
        for (int k = 0; k < count; ++k) {
            if (!more())
                return -1;
            char16_t h = peek();
            int d = h >= '0' && h <= '9' ? h - '0' : (h | 0x20) >= 'a' && (h | 0x20) <= 'f' ? (h | 0x20) - 'a' + 10 : -1;
            if (d < 0)
                return -1;
            v = v * 16 + d;
            ++m_i;
        }
        return v;
    }

    // An escape after '\' (m_i at the character after it). Fills `ranges`
    // for class escapes and returns true, or sets `ch` and returns false.
    bool escape(char32_t& ch, std::vector<std::pair<char32_t, char32_t>>& ranges, bool inClass)
    {
        if (!more())
            throw PatternError { "\\ at end of pattern" };
        char16_t e = m_p[m_i++];
        switch (e) {
        case 'd': ranges.push_back({ '0', '9' }); return true;
        case 'D': ranges = complement({ { '0', '9' } }); return true;
        case 'w': ranges = { { 'a', 'z' }, { 'A', 'Z' }, { '0', '9' }, { '_', '_' } }; return true;
        case 'W': ranges = complement({ { 'a', 'z' }, { 'A', 'Z' }, { '0', '9' }, { '_', '_' } }); return true;
        case 's': addSpaceRanges(ranges); return true;
        case 'S': {
            std::vector<std::pair<char32_t, char32_t>> s;
            addSpaceRanges(s);
            ranges = complement(s);
            return true;
        }
        case 't': ch = '\t'; return false;
        case 'n': ch = '\n'; return false;
        case 'r': ch = '\r'; return false;
        case 'v': ch = '\v'; return false;
        case 'f': ch = '\f'; return false;
        case 'b': ch = '\b'; return false; // only reached inside classes
        case '0': ch = 0; return false;
        case 'c':
            if (more() && ((peek() | 0x20) >= 'a' && (peek() | 0x20) <= 'z')) {
                ch = static_cast<char32_t>(m_p[m_i++] % 32);
                return false;
            }
            ch = '\\';
            --m_i;
            return false;
        case 'x': {
            size_t save = m_i;
            int v = hexDigits(2);
            if (v < 0) {
                m_i = save;
                ch = 'x';
            } else {
                ch = static_cast<char32_t>(v);
            }
            return false;
        }
        case 'u': {
            size_t save = m_i;
            if (more() && peek() == '{') {
                ++m_i;
                char32_t v = 0;
                while (more() && peek() != '}') {
                    int d = hexDigits(1);
                    if (d < 0)
                        throw PatternError { "Invalid Unicode escape" };
                    v = v * 16 + static_cast<char32_t>(d);
                }
                ++m_i;
                ch = v;
                return false;
            }
            int v = hexDigits(4);
            if (v < 0) {
                m_i = save;
                ch = 'u';
                return false;
            }
            ch = static_cast<char32_t>(v);
            // 😀: one code point
            if (ch >= 0xD800 && ch <= 0xDBFF && m_p.compare(m_i, 2, u"\\u") == 0) {
                size_t back = m_i;
                m_i += 2;
                int low = hexDigits(4);
                if (low >= 0xDC00 && low <= 0xDFFF)
                    ch = 0x10000 + ((ch - 0xD800) << 10) + (static_cast<char32_t>(low) - 0xDC00);
                else
                    m_i = back;
            }
            return false;
        }
        default:
            (void)inClass;
            ch = e;
            return false;
        }
    }

    RNode* atom()
    {
        char16_t c = peek();
        if (c == '.') {
            ++m_i;
            return make(RNode::Kind::Any);
        }
        if (c == '(') {
            ++m_i;
            RNode* g = make(RNode::Kind::Group);
            if (more() && peek() == '?') {
                ++m_i;
                if (more() && peek() == ':') {
                    ++m_i;
                } else if (more() && peek() == '<') {
                    ++m_i;
                    std::u16string name;
                    while (more() && peek() != '>')
                        name += m_p[m_i++];
                    expect('>');
                    g->group = ++m_c.groups;
                    m_c.names.push_back({ toUtf8(name), g->group });
                } else {
                    throw PatternError { "Invalid group" };
                }
            } else {
                g->group = ++m_c.groups;
            }
            g->kids.push_back(disjunction());
            expect(')');
            return g;
        }
        if (c == '[')
            return characterClass();
        if (c == '\\') {
            ++m_i;
            // Backreferences: \1 .. \99 (if that many groups), \k<name>
            if (more() && peek() >= '1' && peek() <= '9') {
                size_t save = m_i;
                int n = number();
                if (n <= m_totalGroups) {
                    RNode* b = make(RNode::Kind::Backref);
                    b->group = n;
                    return b;
                }
                m_i = save;
                // Not a backreference: legacy octal escape.
                int v = 0;
                for (int k = 0; k < 3 && more() && peek() >= '0' && peek() <= '7'; ++k)
                    v = v * 8 + (m_p[m_i++] - '0');
                RNode* ch = make(RNode::Kind::Char);
                ch->ch = static_cast<char32_t>(v ? v : m_p[m_i++]);
                return ch;
            }
            if (more() && peek() == 'k' && m_i + 1 < m_p.size() && m_p[m_i + 1] == '<') {
                m_i += 2;
                std::u16string name;
                while (more() && peek() != '>')
                    name += m_p[m_i++];
                expect('>');
                RNode* b = make(RNode::Kind::Backref);
                b->group = -2;
                m_pendingNames.push_back({ b, toUtf8(name) });
                return b;
            }
            char32_t ch = 0;
            std::vector<std::pair<char32_t, char32_t>> ranges;
            if (escape(ch, ranges, false)) {
                RNode* cls = make(RNode::Kind::Class);
                cls->ranges = std::move(ranges);
                return cls;
            }
            RNode* n = make(RNode::Kind::Char);
            n->ch = ch;
            return n;
        }
        if (c == '*' || c == '+' || c == '?')
            throw PatternError { "Nothing to repeat" };
        RNode* n = make(RNode::Kind::Char);
        n->ch = m_c.unicode ? codePointAt() : static_cast<char32_t>(m_p[m_i++]);
        return n;
    }

    RNode* characterClass()
    {
        ++m_i; // [
        RNode* cls = make(RNode::Kind::Class);
        if (more() && peek() == '^') {
            cls->negate = true;
            ++m_i;
        }
        while (more() && peek() != ']') {
            char32_t lo;
            std::vector<std::pair<char32_t, char32_t>> ranges;
            if (peek() == '\\') {
                ++m_i;
                if (escape(lo, ranges, true)) {
                    cls->ranges.insert(cls->ranges.end(), ranges.begin(), ranges.end());
                    continue;
                }
            } else {
                lo = m_c.unicode ? codePointAt() : static_cast<char32_t>(m_p[m_i++]);
            }
            char32_t hi = lo;
            if (m_i + 1 < m_p.size() && peek() == '-' && m_p[m_i + 1] != ']') {
                ++m_i;
                if (peek() == '\\') {
                    ++m_i;
                    std::vector<std::pair<char32_t, char32_t>> r2;
                    if (escape(hi, r2, true)) { // [a-\d]: literal '-'
                        cls->ranges.push_back({ lo, lo });
                        cls->ranges.push_back({ '-', '-' });
                        cls->ranges.insert(cls->ranges.end(), r2.begin(), r2.end());
                        continue;
                    }
                } else {
                    hi = m_c.unicode ? codePointAt() : static_cast<char32_t>(m_p[m_i++]);
                }
                if (hi < lo)
                    throw PatternError { "Range out of order in character class" };
            }
            cls->ranges.push_back({ lo, hi });
        }
        expect(']');
        return cls;
    }

public:
    void resolveNames()
    {
        for (auto& [node, name] : m_pendingNames) {
            for (auto& [n, index] : m_c.names) {
                if (n == name)
                    node->group = index;
            }
            if (node->group < 0)
                throw PatternError { "Invalid named capture referenced" };
        }
    }

private:
    Compiled& m_c;
    std::u16string m_p;
    size_t m_i = 0;
    int m_totalGroups = 0;
    std::vector<std::pair<RNode*, std::string>> m_pendingNames;
};

std::shared_ptr<Compiled> compile(const std::string& source, const std::string& flags)
{
    auto c = std::make_shared<Compiled>();
    for (char f : flags) {
        bool* flag = f == 'g' ? &c->global : f == 'i' ? &c->ignoreCase : f == 'm' ? &c->multiline : f == 's' ? &c->dotAll : f == 'u' || f == 'v' ? &c->unicode : f == 'y' ? &c->sticky : nullptr;
        if (f == 'd')
            continue;
        if (!flag || *flag)
            throw PatternError { "Invalid flags supplied to RegExp constructor '" + flags + "'" };
        *flag = true;
    }
    PatternParser parser(*c, toUtf16(source));
    c->root = parser.parse();
    parser.resolveNames();
    return c;
}

// ---------------------------------------------------------------------------
// Matching
// ---------------------------------------------------------------------------

// A continuation: "the rest of the pattern, from position i".
struct Cont {
    void* context;
    bool (*fn)(void*, size_t);
    bool operator()(size_t i) const { return fn(context, i); }
};

template<typename F>
Cont cont(F& f)
{
    return { &f, [](void* p, size_t i) { return (*static_cast<F*>(p))(i); } };
}

class Matcher {
public:
    Matcher(Realm& realm, const Compiled& c, const std::u16string& s) : captures(static_cast<size_t>(c.groups + 1) * 2, -1), m_realm(realm), m_c(c), m_s(s) {}

    // Tries to match at `start`; fills captures (pairs of start/end, -1 if unset).
    bool matchAt(size_t start)
    {
        std::fill(captures.begin(), captures.end(), -1);
        auto finish = [&](size_t end) {
            captures[0] = static_cast<long>(start);
            captures[1] = static_cast<long>(end);
            return true;
        };
        return match(m_c.root, start, cont(finish));
    }

    std::vector<long> captures;

private:
    char32_t at(size_t i) const { return m_s[i]; }

    bool charMatches(const RNode* n, char32_t c) const
    {
        if (n->kind == RNode::Kind::Any)
            return m_c.dotAll || !isLineTerminator(c);
        if (n->kind == RNode::Kind::Char)
            return m_c.ignoreCase ? fold(n->ch) == fold(c) : n->ch == c;
        // Class
        bool in = false;
        for (auto [lo, hi] : n->ranges) {
            if (c >= lo && c <= hi) {
                in = true;
                break;
            }
            if (m_c.ignoreCase) {
                char32_t f = fold(c);
                // Compare the folded character against the folded range ends
                // (enough for letters).
                if ((f >= fold(lo) && f <= fold(hi)) || (c >= 'a' && c <= 'z' && c - 0x20 >= lo && c - 0x20 <= hi)) {
                    in = true;
                    break;
                }
            }
        }
        return in != n->negate;
    }

    bool singleChar(const RNode* n) const { return n->kind == RNode::Kind::Char || n->kind == RNode::Kind::Any || n->kind == RNode::Kind::Class; }

    // Characters matched by a single-character node at i: 1 (or 2 for an
    // astral code point in unicode mode), 0 if no match.
    size_t stepOne(const RNode* n, size_t i) const
    {
        if (i >= m_s.size())
            return 0;
        char32_t c = at(i);
        size_t width = 1;
        if (m_c.unicode && c >= 0xD800 && c <= 0xDBFF && i + 1 < m_s.size() && m_s[i + 1] >= 0xDC00 && m_s[i + 1] <= 0xDFFF) {
            c = 0x10000 + ((c - 0xD800) << 10) + (m_s[i + 1] - 0xDC00);
            width = 2;
        }
        return charMatches(n, c) ? width : 0;
    }

    void tick()
    {
        if (++m_steps % 100000 == 0)
            m_realm.checkInterrupt();
    }

    bool matchSeq(const std::vector<RNode*>& kids, size_t index, size_t i, const Cont& k)
    {
        if (index == kids.size())
            return k(i);
        auto rest = [&](size_t j) { return matchSeq(kids, index + 1, j, k); };
        return match(kids[index], i, cont(rest));
    }

    bool repeat(const RNode* n, int count, size_t i, const Cont& k)
    {
        tick();
        const RNode* atom = n->kids[0];
        bool canMore = n->max < 0 || count < n->max;
        auto next = [&](size_t j) {
            if (j == i && count >= n->min)
                return false; // an empty iteration can't make progress
            return repeat(n, count + 1, j, k);
        };
        if (count < n->min)
            return match(atom, i, cont(next));
        if (n->greedy) {
            if (canMore) {
                std::vector<long> saved = captures;
                if (match(atom, i, cont(next)))
                    return true;
                captures = std::move(saved);
            }
            return k(i);
        }
        if (k(i))
            return true;
        return canMore && match(atom, i, cont(next));
    }

    bool match(const RNode* n, size_t i, const Cont& k)
    {
        tick();
        switch (n->kind) {
        case RNode::Kind::Empty:
            return k(i);
        case RNode::Kind::Char:
        case RNode::Kind::Any:
        case RNode::Kind::Class: {
            size_t w = stepOne(n, i);
            return w && k(i + w);
        }
        case RNode::Kind::Start:
            return (i == 0 || (m_c.multiline && isLineTerminator(at(i - 1)))) && k(i);
        case RNode::Kind::End:
            return (i == m_s.size() || (m_c.multiline && isLineTerminator(at(i)))) && k(i);
        case RNode::Kind::WordBoundary:
        case RNode::Kind::NotWordBoundary: {
            bool a = i > 0 && isWordChar(at(i - 1)), b = i < m_s.size() && isWordChar(at(i));
            return ((a != b) == (n->kind == RNode::Kind::WordBoundary)) && k(i);
        }
        case RNode::Kind::Seq:
            return matchSeq(n->kids, 0, i, k);
        case RNode::Kind::Alt:
            for (const RNode* alt : n->kids) {
                std::vector<long> saved = captures;
                if (match(alt, i, k))
                    return true;
                captures = std::move(saved);
            }
            return false;
        case RNode::Kind::Group: {
            if (n->group < 0)
                return match(n->kids[0], i, k);
            auto g = static_cast<size_t>(n->group);
            long oldStart = captures[2 * g], oldEnd = captures[2 * g + 1];
            auto close = [&](size_t j) {
                long s0 = captures[2 * g], e0 = captures[2 * g + 1];
                captures[2 * g] = static_cast<long>(i);
                captures[2 * g + 1] = static_cast<long>(j);
                if (k(j))
                    return true;
                captures[2 * g] = s0;
                captures[2 * g + 1] = e0;
                return false;
            };
            if (match(n->kids[0], i, cont(close)))
                return true;
            captures[2 * g] = oldStart;
            captures[2 * g + 1] = oldEnd;
            return false;
        }
        case RNode::Kind::Backref: {
            auto g = static_cast<size_t>(n->group);
            if (g * 2 + 1 >= captures.size() || captures[2 * g] < 0)
                return k(i);
            auto start = static_cast<size_t>(captures[2 * g]), len = static_cast<size_t>(captures[2 * g + 1]) - start;
            if (i + len > m_s.size())
                return false;
            for (size_t j = 0; j < len; ++j) {
                char32_t a = m_s[start + j], b = m_s[i + j];
                if (m_c.ignoreCase ? fold(a) != fold(b) : a != b)
                    return false;
            }
            return k(i + len);
        }
        case RNode::Kind::Look: {
            bool found;
            std::vector<long> saved = captures;
            if (!n->behind) {
                auto accept = [](size_t) { return true; };
                found = match(n->kids[0], i, cont(accept));
            } else {
                found = false;
                for (size_t start = i + 1; start-- > 0 && !found;) {
                    auto endsHere = [&](size_t j) { return j == i; };
                    found = match(n->kids[0], start, cont(endsHere));
                }
            }
            if (n->negate) {
                captures = std::move(saved);
                return !found && k(i);
            }
            if (!found) {
                captures = std::move(saved);
                return false;
            }
            return k(i);
        }
        case RNode::Kind::Repeat: {
            const RNode* atom = n->kids[0];
            if (singleChar(atom) && !m_c.unicode) {
                // Simple atoms repeat in a loop, not one recursion per character.
                size_t limit = n->max < 0 ? m_s.size() - std::min(i, m_s.size()) : static_cast<size_t>(n->max);
                size_t count = 0;
                while (count < limit && stepOne(atom, i + count))
                    ++count;
                if (count < static_cast<size_t>(n->min))
                    return false;
                if (n->greedy) {
                    for (size_t c = count + 1; c-- > static_cast<size_t>(n->min);) {
                        tick();
                        if (k(i + c))
                            return true;
                    }
                } else {
                    for (size_t c = static_cast<size_t>(n->min); c <= count; ++c) {
                        tick();
                        if (k(i + c))
                            return true;
                    }
                }
                return false;
            }
            return repeat(n, 0, i, k);
        }
        }
        return false;
    }

    Realm& m_realm;
    const Compiled& m_c;
    const std::u16string& m_s;
    size_t m_steps = 0;
};

// ---------------------------------------------------------------------------
// The RegExp built-in
// ---------------------------------------------------------------------------

class RegExpObject final : public Object {
public:
    explicit RegExpObject(Object* prototype) : Object(Class::RegExp, prototype) {}
    std::shared_ptr<Compiled> compiled;
    std::string source, flags;
};

RegExpObject* thisRegExp(Realm& r, const Value& self, const char* method)
{
    auto* re = self.isObject() ? dynamic_cast<RegExpObject*>(self.asObject()) : nullptr;
    if (!re)
        r.throwError(ErrorType::TypeError, std::string("RegExp.prototype.") + method + " called on incompatible receiver");
    return re;
}

double lastIndex(Realm& r, RegExpObject* re) { return r.toIntegerOrInfinity(r.get(Value::object(re), "lastIndex")); }
void setLastIndex(Realm& r, RegExpObject* re, double v) { r.set(Value::object(re), "lastIndex", Value::number(v)); }

Value substring(const std::u16string& s, long start, long end)
{
    return Value::string(toUtf8(std::u16string_view(s).substr(static_cast<size_t>(start), static_cast<size_t>(end - start))));
}

// RegExpBuiltinExec: one match from lastIndex (global/sticky) or 0; null if none.
Value execute(Realm& r, RegExpObject* re, const Value& input)
{
    const Compiled& c = *re->compiled;
    const std::u16string& s = input.jsString().utf16(); // cached on the string: no copy per match
    bool useLast = c.global || c.sticky;
    double start = useLast ? lastIndex(r, re) : 0;
    if (start > static_cast<double>(s.size())) {
        if (useLast)
            setLastIndex(r, re, 0);
        return Value::null();
    }
    Matcher m(r, c, s);
    std::optional<size_t> found;
    // A pattern starting with a literal character skips ahead to it.
    const RNode* first = c.root->kind == RNode::Kind::Seq && !c.root->kids.empty() ? c.root->kids[0] : nullptr;
    bool literalStart = first && first->kind == RNode::Kind::Char && !c.ignoreCase && first->ch < 0x10000;
    for (auto pos = static_cast<size_t>(start); pos <= s.size(); ++pos) {
        if (literalStart && !c.sticky) {
            size_t next = s.find(static_cast<char16_t>(first->ch), pos);
            if (next == std::u16string::npos)
                break;
            pos = next;
        }
        if (m.matchAt(pos)) {
            found = pos;
            break;
        }
        if (c.sticky)
            break;
    }
    if (!found) {
        if (useLast)
            setLastIndex(r, re, 0);
        return Value::null();
    }
    if (useLast)
        setLastIndex(r, re, static_cast<double>(m.captures[1]));
    std::vector<Value> items;
    for (size_t g = 0; g <= static_cast<size_t>(c.groups); ++g) {
        long a = m.captures[2 * g], b = m.captures[2 * g + 1];
        items.push_back(a < 0 ? Value::undefined() : substring(s, a, b));
    }
    Object* result = r.newArray(std::move(items));
    r.defineValue(result, "index", Value::number(static_cast<double>(m.captures[0])), true);
    r.defineValue(result, "input", input, true);
    Value groups;
    if (!c.names.empty()) {
        Object* g = r.make<Object>(Class::Object, nullptr);
        for (auto& [name, index] : c.names)
            r.defineValue(g, name, result->elements[static_cast<size_t>(index)], true);
        groups = Value::object(g);
    }
    r.defineValue(result, "groups", groups, true);
    return Value::object(result);
}

// The replacement text for one match ($1, $<name>, $&, $`, $', $$).
std::string substitute(Realm& r, const std::string& replacement, const Value& match, const std::u16string& s, size_t position)
{
    Object* m = match.asObject();
    std::u16string matched = toUtf16(r.toString(m->elements[0]));
    std::string out;
    for (size_t i = 0; i < replacement.size(); ++i) {
        char c = replacement[i];
        if (c != '$' || i + 1 >= replacement.size()) {
            out += c;
            continue;
        }
        char n = replacement[i + 1];
        if (n == '$') {
            out += '$';
            ++i;
        } else if (n == '&') {
            out += toUtf8(matched);
            ++i;
        } else if (n == '`') {
            out += toUtf8(s.substr(0, position));
            ++i;
        } else if (n == '\'') {
            out += toUtf8(s.substr(std::min(s.size(), position + matched.size())));
            ++i;
        } else if (n >= '0' && n <= '9') {
            size_t digits = 1;
            size_t index = static_cast<size_t>(n - '0');
            if (i + 2 < replacement.size() && replacement[i + 2] >= '0' && replacement[i + 2] <= '9') {
                size_t two = index * 10 + static_cast<size_t>(replacement[i + 2] - '0');
                if (two < m->elements.size()) {
                    index = two;
                    digits = 2;
                }
            }
            if (index >= 1 && index < m->elements.size()) {
                if (!m->elements[index].isUndefined())
                    out += r.toString(m->elements[index]);
                i += digits;
            } else {
                out += c;
            }
        } else if (n == '<') {
            size_t close = replacement.find('>', i);
            Value groups = r.get(match, "groups");
            if (close == std::string::npos || groups.isUndefined()) {
                out += c;
                continue;
            }
            Value v = r.get(groups, replacement.substr(i + 2, close - i - 2));
            if (!v.isUndefined())
                out += r.toString(v);
            i = close;
        } else {
            out += c;
        }
    }
    return out;
}

Value regexpReplace(Realm& r, const Value& self, std::span<const Value> args)
{
    RegExpObject* re = thisRegExp(r, self, "[Symbol.replace]");
    Value input = Value::string(r.toString(arg(args, 0)));
    Value replacement = arg(args, 1);
    bool functional = r.isCallable(replacement);
    std::string replacementText = functional ? "" : r.toString(replacement);
    bool global = re->compiled->global;
    if (global)
        setLastIndex(r, re, 0);
    std::vector<Value> results;
    for (;;) {
        Value m = execute(r, re, input);
        if (m.isNull())
            break;
        results.push_back(m);
        if (!global)
            break;
        if (r.toString(m.asObject()->elements[0]).empty()) // an empty match: move on
            setLastIndex(r, re, lastIndex(r, re) + 1);
    }
    std::u16string s = input.jsString().utf16();
    std::u16string out;
    size_t next = 0;
    for (const Value& m : results) {
        Object* mo = m.asObject();
        auto position = static_cast<size_t>(r.toNumber(r.get(m, "index")));
        std::u16string matched = toUtf16(r.toString(mo->elements[0]));
        std::string piece;
        if (functional) {
            std::vector<Value> cargs = mo->elements;
            cargs.push_back(Value::number(static_cast<double>(position)));
            cargs.push_back(input);
            Value groups = r.get(m, "groups");
            if (!groups.isUndefined())
                cargs.push_back(groups);
            piece = r.toString(r.call(replacement, Value::undefined(), cargs));
        } else {
            piece = substitute(r, replacementText, m, s, position);
        }
        if (position >= next) {
            out += s.substr(next, position - next);
            out += toUtf16(piece);
            next = position + matched.size();
        }
    }
    if (next < s.size())
        out += s.substr(next);
    return Value::string(toUtf8(out));
}

} // namespace

namespace builtins {

void installRegExp(Realm& realm)
{
    Object* proto = realm.regexpPrototype;
    Function* ctor = defineConstructor(realm, "RegExp", 2, proto, [](Realm& r, const Value&, std::span<const Value> args, Object* newTarget) {
        Value pattern = arg(args, 0), flagsValue = arg(args, 1);
        std::string source, flags;
        if (auto* existing = pattern.isObject() ? dynamic_cast<RegExpObject*>(pattern.asObject()) : nullptr) {
            if (!newTarget && flagsValue.isUndefined())
                return pattern;
            source = existing->source;
            flags = flagsValue.isUndefined() ? existing->flags : r.toString(flagsValue);
        } else {
            source = pattern.isUndefined() ? "(?:)" : r.toString(pattern);
            flags = flagsValue.isUndefined() ? "" : r.toString(flagsValue);
        }
        Object* p = r.regexpPrototype;
        if (newTarget) {
            Value np = r.get(Value::object(newTarget), "prototype");
            if (np.isObject())
                p = np.asObject();
        }
        auto* re = r.make<RegExpObject>(p);
        try {
            re->compiled = compile(source.empty() ? "(?:)" : source, flags);
        } catch (const PatternError& e) {
            r.throwError(ErrorType::SyntaxError, "Invalid regular expression: /" + source + "/" + flags + ": " + e.message);
        }
        re->source = source.empty() ? "(?:)" : source;
        std::string ordered;
        for (char f : std::string("dgimsuvy")) {
            if (flags.find(f) != std::string::npos)
                ordered += f;
        }
        re->flags = ordered;
        Property li;
        li.value = Value::number(0);
        li.enumerable = false;
        li.configurable = false;
        re->properties.set("lastIndex", li);
        return Value::object(re);
    });
    (void)ctor;

    struct FlagGetter {
        const char* name;
        bool Compiled::* field;
    };
    for (FlagGetter f : { FlagGetter { "global", &Compiled::global }, FlagGetter { "ignoreCase", &Compiled::ignoreCase },
                          FlagGetter { "multiline", &Compiled::multiline }, FlagGetter { "dotAll", &Compiled::dotAll },
                          FlagGetter { "unicode", &Compiled::unicode }, FlagGetter { "sticky", &Compiled::sticky } }) {
        auto field = f.field;
        realm.defineAccessor(proto, f.name, [field](Realm& r, const Value& self, std::span<const Value>, Object*) {
            if (self.isObject() && self.asObject() == r.regexpPrototype)
                return Value::undefined();
            return Value::boolean((*thisRegExp(r, self, "flag")->compiled).*field);
        });
    }
    realm.defineAccessor(proto, "source", [](Realm& r, const Value& self, std::span<const Value>, Object*) {
        if (self.isObject() && self.asObject() == r.regexpPrototype)
            return Value::string("(?:)");
        return Value::string(thisRegExp(r, self, "source")->source);
    });
    realm.defineAccessor(proto, "flags", [](Realm& r, const Value& self, std::span<const Value>, Object*) {
        if (self.isObject() && self.asObject() == r.regexpPrototype)
            return Value::string("");
        return Value::string(thisRegExp(r, self, "flags")->flags);
    });
    realm.method(proto, "exec", 1, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        return execute(r, thisRegExp(r, self, "exec"), Value::string(r.toString(arg(args, 0))));
    });
    realm.method(proto, "test", 1, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        return Value::boolean(!execute(r, thisRegExp(r, self, "test"), Value::string(r.toString(arg(args, 0)))).isNull());
    });
    realm.method(proto, "toString", 0, [](Realm& r, const Value& self, std::span<const Value>, Object*) {
        return Value::string("/" + r.toString(r.get(self, "source")) + "/" + r.toString(r.get(self, "flags")));
    });
    realm.method(proto, "compile", 2, [](Realm&, const Value& self, std::span<const Value>, Object*) { return self; });

    // What String.prototype.replace/split/match/matchAll/search call.
    realm.method(proto, "\x01replace", 2, [](Realm& r, const Value& self, std::span<const Value> args, Object*) { return regexpReplace(r, self, args); });
    realm.method(proto, "\x01replaceAll", 2, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        if (!thisRegExp(r, self, "replaceAll")->compiled->global)
            r.throwError(ErrorType::TypeError, "replaceAll must be called with a global RegExp");
        return regexpReplace(r, self, args);
    });
    realm.method(proto, "\x01match", 1, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        RegExpObject* re = thisRegExp(r, self, "[Symbol.match]");
        Value input = Value::string(r.toString(arg(args, 0)));
        if (!re->compiled->global)
            return execute(r, re, input);
        setLastIndex(r, re, 0);
        std::vector<Value> matches;
        for (;;) {
            Value m = execute(r, re, input);
            if (m.isNull())
                break;
            Value text = m.asObject()->elements[0];
            matches.push_back(text);
            if (r.toString(text).empty())
                setLastIndex(r, re, lastIndex(r, re) + 1);
        }
        return matches.empty() ? Value::null() : Value::object(r.newArray(std::move(matches)));
    });
    realm.method(proto, "\x01matchAll", 1, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        RegExpObject* re = thisRegExp(r, self, "[Symbol.matchAll]");
        if (!re->compiled->global)
            r.throwError(ErrorType::TypeError, "String.prototype.matchAll called with a non-global RegExp argument");
        Value input = Value::string(r.toString(arg(args, 0)));
        setLastIndex(r, re, 0);
        std::vector<Value> matches;
        for (;;) {
            Value m = execute(r, re, input);
            if (m.isNull())
                break;
            matches.push_back(m);
            if (r.toString(m.asObject()->elements[0]).empty())
                setLastIndex(r, re, lastIndex(r, re) + 1);
        }
        return r.makeIterator(Value::object(r.newArray(std::move(matches))), Iterator::Kind::Values);
    });
    realm.method(proto, "\x01search", 1, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        RegExpObject* re = thisRegExp(r, self, "[Symbol.search]");
        std::u16string s = toUtf16(r.toString(arg(args, 0)));
        Matcher m(r, *re->compiled, s);
        for (size_t pos = 0; pos <= s.size(); ++pos) {
            if (m.matchAt(pos))
                return Value::number(static_cast<double>(pos));
            if (re->compiled->sticky)
                break;
        }
        return Value::number(-1);
    });
    realm.method(proto, "\x01split", 2, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        RegExpObject* re = thisRegExp(r, self, "[Symbol.split]");
        std::u16string s = toUtf16(r.toString(arg(args, 0)));
        double limit = arg(args, 1).isUndefined() ? 4294967295.0 : static_cast<double>(r.toUint32(arg(args, 1)));
        std::vector<Value> out;
        if (limit == 0)
            return Value::object(r.newArray());
        Matcher m(r, *re->compiled, s);
        if (s.empty()) {
            if (!m.matchAt(0))
                out.push_back(Value::string(""));
            return Value::object(r.newArray(std::move(out)));
        }
        // ECMA-262 RegExp.prototype[@@split]: match exactly at each q.
        size_t p = 0, q = 0;
        while (q < s.size()) {
            if (!m.matchAt(q)) {
                ++q;
                continue;
            }
            size_t e = std::min(static_cast<size_t>(m.captures[1]), s.size());
            if (e == p) {
                ++q;
                continue;
            }
            out.push_back(substring(s, static_cast<long>(p), static_cast<long>(q)));
            if (static_cast<double>(out.size()) >= limit)
                return Value::object(r.newArray(std::move(out)));
            for (size_t g = 1; g <= static_cast<size_t>(re->compiled->groups); ++g) {
                long a = m.captures[2 * g], b = m.captures[2 * g + 1];
                out.push_back(a < 0 ? Value::undefined() : substring(s, a, b));
                if (static_cast<double>(out.size()) >= limit)
                    return Value::object(r.newArray(std::move(out)));
            }
            p = e;
            q = p;
        }
        out.push_back(substring(s, static_cast<long>(p), static_cast<long>(s.size())));
        return Value::object(r.newArray(std::move(out)));
    });
}

} // namespace builtins

} // namespace talon::js
