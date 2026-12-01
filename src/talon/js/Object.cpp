#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>

#include "talon/js/Realm.h"

namespace talon::js {

// ---------------------------------------------------------------------------
// Strings
// ---------------------------------------------------------------------------

std::u16string toUtf16(std::string_view s)
{
    std::u16string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        auto c = static_cast<unsigned char>(s[i]);
        uint32_t cp;
        size_t n;
        if (c < 0x80) {
            cp = c;
            n = 1;
        } else if (c < 0xE0 && i + 1 < s.size()) {
            cp = ((c & 0x1Fu) << 6) | (static_cast<unsigned char>(s[i + 1]) & 0x3Fu);
            n = 2;
        } else if (c < 0xF0 && i + 2 < s.size()) {
            cp = ((c & 0x0Fu) << 12) | ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 6) | (static_cast<unsigned char>(s[i + 2]) & 0x3Fu);
            n = 3;
        } else if (i + 3 < s.size()) {
            cp = ((c & 0x07u) << 18) | ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 12) | ((static_cast<unsigned char>(s[i + 2]) & 0x3Fu) << 6)
                | (static_cast<unsigned char>(s[i + 3]) & 0x3Fu);
            n = 4;
        } else {
            cp = 0xFFFD;
            n = 1;
        }
        i += n;
        if (cp >= 0x10000) {
            cp -= 0x10000;
            out += static_cast<char16_t>(0xD800 + (cp >> 10));
            out += static_cast<char16_t>(0xDC00 + (cp & 0x3FF));
        } else {
            out += static_cast<char16_t>(cp);
        }
    }
    return out;
}

std::string toUtf8(std::u16string_view s)
{
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        uint32_t cp = s[i];
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < s.size() && s[i + 1] >= 0xDC00 && s[i + 1] <= 0xDFFF) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (s[i + 1] - 0xDC00u);
            ++i;
        }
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
    return out;
}

bool JsString::isAscii() const
{
    if (m_ascii < 0) {
        m_ascii = 1;
        for (char c : text) {
            if (static_cast<unsigned char>(c) >= 0x80) {
                m_ascii = 0;
                break;
            }
        }
    }
    return m_ascii == 1;
}

const std::u16string& JsString::utf16() const
{
    if (!m_utf16)
        m_utf16 = std::make_unique<std::u16string>(toUtf16(text));
    return *m_utf16;
}

size_t JsString::length() const { return isAscii() ? text.size() : utf16().size(); }

char16_t JsString::unitAt(size_t index) const
{
    return isAscii() ? static_cast<char16_t>(static_cast<unsigned char>(text[index])) : utf16()[index];
}

// ---------------------------------------------------------------------------
// Property tables
// ---------------------------------------------------------------------------

constexpr size_t kIndexThreshold = 8;

void PropertyTable::buildIndex()
{
    m_index = std::make_unique<std::unordered_map<std::string_view, size_t>>();
    m_index->reserve(m_entries.size() * 2);
    for (size_t i = 0; i < m_entries.size(); ++i)
        (*m_index)[m_entries[i].first] = i;
}

Property* PropertyTable::find(std::string_view key)
{
    if (m_index) {
        auto it = m_index->find(key);
        return it == m_index->end() ? nullptr : &m_entries[it->second].second;
    }
    for (auto& [k, p] : m_entries) {
        if (k == key)
            return &p;
    }
    return nullptr;
}

const Property* PropertyTable::find(std::string_view key) const { return const_cast<PropertyTable*>(this)->find(key); }

Property& PropertyTable::set(const std::string& key, Property property)
{
    if (Property* existing = find(key)) {
        *existing = std::move(property);
        return *existing;
    }
    // Growing the vector moves the strings the index points into.
    bool reindex = m_entries.size() == m_entries.capacity() || (!m_index && m_entries.size() + 1 > kIndexThreshold);
    m_entries.emplace_back(key, std::move(property));
    if (reindex && m_entries.size() > kIndexThreshold)
        buildIndex();
    else if (m_index)
        (*m_index)[m_entries.back().first] = m_entries.size() - 1;
    return m_entries.back().second;
}

bool PropertyTable::remove(std::string_view key)
{
    for (size_t i = 0; i < m_entries.size(); ++i) {
        if (m_entries[i].first == key) {
            m_entries.erase(m_entries.begin() + static_cast<std::ptrdiff_t>(i));
            if (m_index)
                buildIndex();
            return true;
        }
    }
    return false;
}

std::vector<std::string> PropertyTable::keys() const
{
    std::vector<std::string> out;
    out.reserve(m_entries.size());
    for (const auto& [k, p] : m_entries)
        out.push_back(k);
    return out;
}

// ---------------------------------------------------------------------------
// Garbage collector tracing
// ---------------------------------------------------------------------------

namespace {
void push(std::vector<Object*>& out, const Value& v)
{
    if (v.isObject())
        out.push_back(v.asObject());
}
} // namespace

void Object::trace(std::vector<Object*>& out) const
{
    if (proto)
        out.push_back(proto);
    properties.forEach([&](const std::string&, const Property& p) {
        push(out, p.value);
        if (p.getter)
            out.push_back(p.getter);
        if (p.setter)
            out.push_back(p.setter);
    });
    for (const Value& v : elements)
        push(out, v);
    push(out, internal);
}

void Function::trace(std::vector<Object*>& out) const
{
    Object::trace(out);
    if (scope)
        out.push_back(scope);
    if (homeObject)
        out.push_back(homeObject);
    if (boundTarget)
        out.push_back(boundTarget);
    push(out, boundThis);
    for (const Value& v : boundArgs)
        push(out, v);
}

void Environment::trace(std::vector<Object*>& out) const
{
    if (parent)
        out.push_back(parent);
    for (const auto& [name, binding] : bindings)
        push(out, binding.value);
    push(out, thisValue);
    if (function)
        out.push_back(function);
    if (newTarget)
        out.push_back(newTarget);
}

void Collection::trace(std::vector<Object*>& out) const
{
    Object::trace(out);
    for (size_t i = 0; i < entries.size(); ++i) {
        if (removed[i])
            continue;
        push(out, entries[i].first);
        push(out, entries[i].second);
    }
}

void Iterator::trace(std::vector<Object*>& out) const
{
    Object::trace(out);
    push(out, target);
}

// ---------------------------------------------------------------------------
// Numbers
// ---------------------------------------------------------------------------

std::string numberToString(double n)
{
    if (std::isnan(n))
        return "NaN";
    if (n == 0)
        return "0";
    if (std::isinf(n))
        return n > 0 ? "Infinity" : "-Infinity";
    if (n == std::trunc(n) && std::abs(n) < 1e21) {
        char buffer[32];
        auto [end, error] = std::to_chars(buffer, buffer + sizeof buffer, n, std::chars_format::fixed);
        return std::string(buffer, end);
    }
    // Shortest round-trip digits, then JavaScript's layout (ECMA-262 6.1.6.1.20).
    char buffer[64];
    auto [end, error] = std::to_chars(buffer, buffer + sizeof buffer, std::abs(n), std::chars_format::scientific);
    std::string sci(buffer, end); // d.ddde±xx
    size_t e = sci.find('e');
    std::string digits = sci.substr(0, e);
    digits.erase(std::remove(digits.begin(), digits.end(), '.'), digits.end());
    int exponent = std::stoi(sci.substr(e + 1)) + 1; // position of the decimal point
    int k = static_cast<int>(digits.size());
    std::string out = n < 0 ? "-" : "";
    if (k <= exponent && exponent <= 21) {
        out += digits + std::string(static_cast<size_t>(exponent - k), '0');
    } else if (0 < exponent && exponent <= 21) {
        out += digits.substr(0, static_cast<size_t>(exponent)) + "." + digits.substr(static_cast<size_t>(exponent));
    } else if (-6 < exponent && exponent <= 0) {
        out += "0." + std::string(static_cast<size_t>(-exponent), '0') + digits;
    } else {
        int shown = exponent - 1;
        out += digits.substr(0, 1);
        if (k > 1)
            out += "." + digits.substr(1);
        out += shown >= 0 ? "e+" + std::to_string(shown) : "e" + std::to_string(shown);
    }
    return out;
}

double stringToNumber(std::string_view text)
{
    auto isSpace = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; };
    while (!text.empty() && isSpace(text.front()))
        text.remove_prefix(1);
    while (!text.empty() && isSpace(text.back()))
        text.remove_suffix(1);
    if (text.empty())
        return 0;
    if (text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X' || text[1] == 'o' || text[1] == 'O' || text[1] == 'b' || text[1] == 'B')) {
        int base = (text[1] | 0x20) == 'x' ? 16 : (text[1] | 0x20) == 'o' ? 8 : 2;
        double value = 0;
        for (char c : text.substr(2)) {
            int d = c >= '0' && c <= '9' ? c - '0' : (c | 0x20) >= 'a' && (c | 0x20) <= 'f' ? (c | 0x20) - 'a' + 10 : 99;
            if (d >= base)
                return std::nan("");
            value = value * base + d;
        }
        return value;
    }
    bool negative = false;
    std::string_view body = text;
    if (body[0] == '+' || body[0] == '-') {
        negative = body[0] == '-';
        body.remove_prefix(1);
    }
    if (body == "Infinity")
        return negative ? -INFINITY : INFINITY;
    for (char c : body) {
        if (!((c >= '0' && c <= '9') || c == '.' || c == 'e' || c == 'E' || c == '+' || c == '-'))
            return std::nan("");
    }
    double value = 0;
    auto [end, error] = std::from_chars(body.data(), body.data() + body.size(), value);
    if (error != std::errc() || end != body.data() + body.size()) {
        // from_chars rejects "5." and ".5"; std::strtod takes both.
        std::string copy(body);
        char* stop = nullptr;
        value = std::strtod(copy.c_str(), &stop);
        if (*stop != '\0' || copy.empty())
            return std::nan("");
    }
    return negative ? -value : value;
}

std::optional<uint32_t> arrayIndex(std::string_view key)
{
    if (key.empty() || key.size() > 10 || (key.size() > 1 && key[0] == '0'))
        return std::nullopt;
    uint64_t v = 0;
    for (char c : key) {
        if (c < '0' || c > '9')
            return std::nullopt;
        v = v * 10 + static_cast<uint64_t>(c - '0');
    }
    if (v >= 4294967295u)
        return std::nullopt;
    return static_cast<uint32_t>(v);
}

} // namespace talon::js
