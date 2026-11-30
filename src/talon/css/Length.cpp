#include "talon/css/Length.h"

#include <algorithm>
#include <charconv>
#include <string>
#include <vector>

namespace talon::css {

namespace {

char toLower(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c; }

// A value inside calc(): either a length (in px) or a plain number.
struct Value {
    float amount = 0;
    bool isLength = false;
};

// Recursive descent over a math expression:
//   sum     := product (('+' | '-') product)*
//   product := factor (('*' | '/') factor)*
//   factor  := '(' sum ')' | function '(' ... ')' | number [unit]
class Parser {
public:
    Parser(std::string_view text, const LengthContext& context) : m_text(text), m_context(context) {}

    std::optional<Value> parseWhole()
    {
        auto value = sum();
        skipSpace();
        if (!value || m_pos != m_text.size())
            return std::nullopt;
        return value;
    }

private:
    void skipSpace()
    {
        while (m_pos < m_text.size() && (m_text[m_pos] == ' ' || m_text[m_pos] == '\t' || m_text[m_pos] == '\n'))
            ++m_pos;
    }

    bool consume(char c)
    {
        skipSpace();
        if (m_pos < m_text.size() && m_text[m_pos] == c) {
            ++m_pos;
            return true;
        }
        return false;
    }

    std::optional<Value> sum()
    {
        auto left = product();
        while (left) {
            skipSpace();
            if (m_pos >= m_text.size() || (m_text[m_pos] != '+' && m_text[m_pos] != '-'))
                break;
            char op = m_text[m_pos++];
            auto right = product();
            if (!right)
                return std::nullopt;
            // Adding a bare 0 to a length is fine; otherwise both must match.
            bool isLength = left->isLength || right->isLength;
            left = Value { op == '+' ? left->amount + right->amount : left->amount - right->amount, isLength };
        }
        return left;
    }

    std::optional<Value> product()
    {
        auto left = factor();
        while (left) {
            skipSpace();
            if (m_pos >= m_text.size() || (m_text[m_pos] != '*' && m_text[m_pos] != '/'))
                break;
            char op = m_text[m_pos++];
            auto right = factor();
            if (!right)
                return std::nullopt;
            if (op == '*') {
                if (left->isLength && right->isLength)
                    return std::nullopt; // px * px isn't a length
                left = Value { left->amount * right->amount, left->isLength || right->isLength };
            } else {
                if (right->isLength || right->amount == 0)
                    return std::nullopt;
                left = Value { left->amount / right->amount, left->isLength };
            }
        }
        return left;
    }

    std::optional<Value> factor()
    {
        skipSpace();
        if (consume('('))
            return closeWith(sum());

        // A function: calc(), min(), max(), clamp()
        size_t start = m_pos;
        while (m_pos < m_text.size() && ((m_text[m_pos] >= 'a' && m_text[m_pos] <= 'z') || m_text[m_pos] == '-'))
            ++m_pos;
        std::string_view name = m_text.substr(start, m_pos - start);
        if (!name.empty() && name != "-" && m_pos < m_text.size() && m_text[m_pos] == '(') {
            ++m_pos;
            if (name == "calc")
                return closeWith(sum());
            if (name == "min" || name == "max" || name == "clamp") {
                std::vector<Value> args;
                do {
                    auto arg = sum();
                    if (!arg)
                        return std::nullopt;
                    args.push_back(*arg);
                } while (consume(','));
                if (!consume(')') || args.empty())
                    return std::nullopt;
                bool isLength = std::any_of(args.begin(), args.end(), [](const Value& v) { return v.isLength; });
                if (name == "clamp") {
                    if (args.size() != 3)
                        return std::nullopt;
                    return Value { std::max(args[0].amount, std::min(args[1].amount, args[2].amount)), isLength };
                }
                float result = args[0].amount;
                for (const Value& v : args)
                    result = name == "min" ? std::min(result, v.amount) : std::max(result, v.amount);
                return Value { result, isLength };
            }
            return std::nullopt; // env(), attr(), ...: not supported
        }
        m_pos = start;
        return number();
    }

    std::optional<Value> closeWith(std::optional<Value> value)
    {
        if (!value || !consume(')'))
            return std::nullopt;
        return value;
    }

    std::optional<Value> number()
    {
        skipSpace();
        float n = 0;
        const char* begin = m_text.data() + m_pos;
        const char* end = m_text.data() + m_text.size();
        if (begin < end && *begin == '+')
            ++begin;
        auto [after, error] = std::from_chars(begin, end, n);
        if (error != std::errc())
            return std::nullopt;
        m_pos = static_cast<size_t>(after - m_text.data());

        size_t unitStart = m_pos;
        while (m_pos < m_text.size() && ((m_text[m_pos] >= 'a' && m_text[m_pos] <= 'z') || m_text[m_pos] == '%'))
            ++m_pos;
        std::string_view unit = m_text.substr(unitStart, m_pos - unitStart);
        if (unit.empty())
            return Value { n, false };
        auto px = toPixels(n, unit);
        if (!px)
            return std::nullopt;
        return Value { *px, true };
    }

    std::optional<float> toPixels(float n, std::string_view unit) const
    {
        const LengthContext& c = m_context;
        if (unit == "px") return n;
        if (unit == "em") return n * c.fontSize;
        if (unit == "rem") return n * c.rootFontSize;
        if (unit == "%") {
            if (!c.percentBase)
                return std::nullopt;
            return n * *c.percentBase / 100;
        }
        if (unit == "pt") return n * 4 / 3;
        if (unit == "pc") return n * 16;
        if (unit == "in") return n * 96;
        if (unit == "cm") return n * 96 / 2.54f;
        if (unit == "mm") return n * 96 / 25.4f;
        if (unit == "q") return n * 96 / 101.6f;
        if (unit == "ex" || unit == "ch") return n * c.fontSize / 2;
        if (unit == "vw" || unit == "svw" || unit == "lvw" || unit == "dvw") return n * c.viewportWidth / 100;
        if (unit == "vh" || unit == "svh" || unit == "lvh" || unit == "dvh") return n * c.viewportHeight / 100;
        if (unit == "vmin") return n * std::min(c.viewportWidth, c.viewportHeight) / 100;
        if (unit == "vmax") return n * std::max(c.viewportWidth, c.viewportHeight) / 100;
        return std::nullopt;
    }

    std::string_view m_text;
    size_t m_pos = 0;
    const LengthContext& m_context;
};

} // namespace

std::optional<float> resolveLength(std::string_view value, const LengthContext& context)
{
    std::string v(value);
    for (char& c : v)
        c = toLower(c);
    while (!v.empty() && (v.back() == ' ' || v.back() == '\t'))
        v.pop_back();
    size_t first = v.find_first_not_of(" \t");
    if (first == std::string::npos)
        return std::nullopt;
    v.erase(0, first);
    if (v == "auto" || v == "none" || v == "normal")
        return std::nullopt;

    auto result = Parser(v, context).parseWhole();
    if (!result)
        return std::nullopt;
    // A bare number is only a length when it's 0.
    if (!result->isLength && result->amount != 0)
        return std::nullopt;
    return result->amount;
}

} // namespace talon::css
