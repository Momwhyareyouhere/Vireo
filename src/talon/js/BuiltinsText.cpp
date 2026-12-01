// The built-in library, part 2: String, Number, Boolean, Math, JSON, Date
// and the parsing functions.

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <ctime>
#include <random>

#include "talon/js/Builtins.h"

namespace talon::js {

using builtins::arg;

namespace {

// --- Strings ---

Value stringValue(Realm& r, const Value& self, const char* method)
{
    if (self.isString())
        return self;
    if (self.isObject() && self.asObject()->cls == Class::String && self.asObject()->internal.isString())
        return self.asObject()->internal;
    if (self.isNullish())
        r.throwError(ErrorType::TypeError, std::string("String.prototype.") + method + " called on null or undefined");
    return Value::string(r.toString(self));
}

Value slice16(const JsString& s, size_t start, size_t end)
{
    if (start >= end)
        return Value::string("");
    if (s.isAscii())
        return Value::string(s.text.substr(start, end - start));
    return Value::string(toUtf8(std::u16string_view(s.utf16()).substr(start, end - start)));
}

// UTF-16 position of `needle` in `s` at or after `from` (npos if none).
size_t find16(const JsString& s, const std::string& needle, size_t from, bool last = false)
{
    bool ascii = s.isAscii();
    for (char c : needle)
        ascii = ascii && static_cast<unsigned char>(c) < 0x80;
    if (ascii) {
        if (last)
            return s.text.rfind(needle, from);
        return s.text.find(needle, from);
    }
    std::u16string n = toUtf16(needle);
    return last ? s.utf16().rfind(n, from) : s.utf16().find(n, from);
}

size_t clampIndex(Realm& r, const Value& v, size_t length, size_t fallback)
{
    if (v.isUndefined())
        return fallback;
    double n = r.toIntegerOrInfinity(v);
    return static_cast<size_t>(std::clamp(n, 0.0, static_cast<double>(length)));
}

size_t relative(Realm& r, const Value& v, size_t length, size_t fallback)
{
    if (v.isUndefined())
        return fallback;
    double n = r.toIntegerOrInfinity(v);
    auto len = static_cast<double>(length);
    if (n < 0)
        n = std::max(0.0, len + n);
    return static_cast<size_t>(std::min(n, len));
}

bool isJsSpace(char16_t c)
{
    return c == ' ' || (c >= 9 && c <= 13) || c == 0xA0 || c == 0xFEFF || c == 0x1680 || (c >= 0x2000 && c <= 0x200A) || c == 0x2028
        || c == 0x2029 || c == 0x202F || c == 0x205F || c == 0x3000;
}

std::u16string changeCase(std::u16string s, bool upper)
{
    for (char16_t& c : s) {
        if (upper) {
            if ((c >= 'a' && c <= 'z') || (c >= 0xE0 && c <= 0xFE && c != 0xF7) || (c >= 0x3B1 && c <= 0x3C9 && c != 0x3C2) || (c >= 0x430 && c <= 0x44F))
                c = static_cast<char16_t>(c - 0x20);
            else if (c >= 0x450 && c <= 0x45F)
                c = static_cast<char16_t>(c - 0x50);
            else if (c == 0x3C2)
                c = 0x3A3;
        } else {
            if ((c >= 'A' && c <= 'Z') || (c >= 0xC0 && c <= 0xDE && c != 0xD7) || (c >= 0x391 && c <= 0x3A9) || (c >= 0x410 && c <= 0x42F))
                c = static_cast<char16_t>(c + 0x20);
            else if (c >= 0x400 && c <= 0x40F)
                c = static_cast<char16_t>(c + 0x50);
        }
    }
    return s;
}

// "$&", "$$", "$`", "$'" in a replacement string.
std::string expandReplacement(const std::string& replacement, const std::string& match, const std::string& before, const std::string& after)
{
    std::string out;
    for (size_t i = 0; i < replacement.size(); ++i) {
        if (replacement[i] == '$' && i + 1 < replacement.size()) {
            char n = replacement[i + 1];
            if (n == '$') {
                out += '$';
                ++i;
                continue;
            }
            if (n == '&') {
                out += match;
                ++i;
                continue;
            }
            if (n == '`') {
                out += before;
                ++i;
                continue;
            }
            if (n == '\'') {
                out += after;
                ++i;
                continue;
            }
        }
        out += replacement[i];
    }
    return out;
}

Value replaceString(Realm& r, const Value& self, std::span<const Value> args, bool all)
{
    Value str = stringValue(r, self, "replace");
    Value pattern = arg(args, 0), replacement = arg(args, 1);
    // Patterns that know how to replace (RegExp) do it themselves.
    if (pattern.isObject()) {
        Value method = r.get(pattern, all ? "\x01replaceAll" : "\x01replace");
        if (r.isCallable(method)) {
            Value cargs[] = { str, replacement };
            return r.call(method, pattern, cargs);
        }
    }
    const std::string& s = str.asString();
    std::string needle = r.toString(pattern);
    std::string out;
    size_t pos = 0;
    for (;;) {
        size_t at = s.find(needle, pos);
        if (at == std::string::npos)
            break;
        out += s.substr(pos, at - pos);
        if (r.isCallable(replacement)) {
            Value cargs[] = { Value::string(needle), Value::number(static_cast<double>(at)), str };
            out += r.toString(r.call(replacement, Value::undefined(), cargs));
        } else {
            out += expandReplacement(r.toString(replacement), needle, s.substr(0, at), s.substr(at + needle.size()));
        }
        pos = at + needle.size();
        if (!all)
            break;
        if (needle.empty()) {
            if (pos >= s.size())
                break;
            out += s[pos++];
        }
    }
    out += s.substr(std::min(pos, s.size()));
    return Value::string(std::move(out));
}

// --- Numbers ---

double thisNumber(Realm& r, const Value& self, const char* method)
{
    if (self.isNumber())
        return self.asNumber();
    if (self.isObject() && self.asObject()->cls == Class::Number && self.asObject()->internal.isNumber())
        return self.asObject()->internal.asNumber();
    r.throwError(ErrorType::TypeError, std::string("Number.prototype.") + method + " requires a number");
}

std::string toRadix(double n, int radix)
{
    if (std::isnan(n))
        return "NaN";
    if (std::isinf(n))
        return n > 0 ? "Infinity" : "-Infinity";
    static const char* digits = "0123456789abcdefghijklmnopqrstuvwxyz";
    bool negative = n < 0;
    n = std::abs(n);
    double integer = std::floor(n), fraction = n - integer;
    std::string out;
    do {
        double digit = std::fmod(integer, radix);
        out.insert(out.begin(), digits[static_cast<int>(digit)]);
        integer = std::floor(integer / radix);
    } while (integer > 0);
    if (fraction > 0) {
        out += '.';
        for (int i = 0; i < 20 && fraction > 0; ++i) {
            fraction *= radix;
            double digit = std::floor(fraction);
            out += digits[static_cast<int>(digit)];
            fraction -= digit;
        }
    }
    return negative ? "-" + out : out;
}

double parseIntImpl(Realm& r, const std::string& text, const Value& radixValue)
{
    size_t i = 0;
    while (i < text.size() && isJsSpace(static_cast<char16_t>(static_cast<unsigned char>(text[i]))))
        ++i;
    bool negative = false;
    if (i < text.size() && (text[i] == '+' || text[i] == '-'))
        negative = text[i++] == '-';
    int radix = radixValue.isUndefined() ? 0 : r.toInt32(radixValue);
    if ((radix == 0 || radix == 16) && i + 1 < text.size() && text[i] == '0' && (text[i + 1] == 'x' || text[i + 1] == 'X')) {
        i += 2;
        radix = 16;
    }
    if (radix == 0)
        radix = 10;
    if (radix < 2 || radix > 36)
        return std::nan("");
    double value = 0;
    bool any = false;
    for (; i < text.size(); ++i) {
        char c = text[i];
        int d = c >= '0' && c <= '9' ? c - '0' : (c | 0x20) >= 'a' && (c | 0x20) <= 'z' ? (c | 0x20) - 'a' + 10 : 99;
        if (d >= radix)
            break;
        value = value * radix + d;
        any = true;
    }
    if (!any)
        return std::nan("");
    return negative ? -value : value;
}

double parseFloatImpl(const std::string& text)
{
    size_t i = 0;
    while (i < text.size() && isJsSpace(static_cast<char16_t>(static_cast<unsigned char>(text[i]))))
        ++i;
    std::string rest = text.substr(i);
    for (const char* inf : { "Infinity", "+Infinity", "-Infinity" }) {
        if (rest.starts_with(inf))
            return rest[0] == '-' ? -INFINITY : INFINITY;
    }
    // The longest prefix that's a decimal number.
    size_t end = 0;
    if (end < rest.size() && (rest[end] == '+' || rest[end] == '-'))
        ++end;
    size_t digitsStart = end;
    while (end < rest.size() && rest[end] >= '0' && rest[end] <= '9')
        ++end;
    if (end < rest.size() && rest[end] == '.') {
        ++end;
        while (end < rest.size() && rest[end] >= '0' && rest[end] <= '9')
            ++end;
    }
    if (end == digitsStart || (end == digitsStart + 1 && rest[digitsStart] == '.'))
        return std::nan("");
    if (end < rest.size() && (rest[end] == 'e' || rest[end] == 'E')) {
        size_t e = end + 1;
        if (e < rest.size() && (rest[e] == '+' || rest[e] == '-'))
            ++e;
        if (e < rest.size() && rest[e] >= '0' && rest[e] <= '9') {
            while (e < rest.size() && rest[e] >= '0' && rest[e] <= '9')
                ++e;
            end = e;
        }
    }
    return std::strtod(rest.substr(0, end).c_str(), nullptr);
}

std::string withThousands(double n, int maxFraction)
{
    char buffer[64];
    std::snprintf(buffer, sizeof buffer, "%.*f", maxFraction, std::abs(n));
    std::string s = buffer;
    std::string integer = s.substr(0, s.find('.')), fraction = s.find('.') == std::string::npos ? "" : s.substr(s.find('.') + 1);
    while (!fraction.empty() && fraction.back() == '0')
        fraction.pop_back();
    std::string grouped;
    for (size_t i = 0; i < integer.size(); ++i) {
        if (i && (integer.size() - i) % 3 == 0)
            grouped += ',';
        grouped += integer[i];
    }
    return (n < 0 ? "-" : "") + grouped + (fraction.empty() ? "" : "." + fraction);
}

// --- JSON ---

class JsonParser {
public:
    JsonParser(Realm& realm, const std::string& text) : m_realm(realm), m_text(text) {}

    Value parse()
    {
        Value v = value();
        space();
        if (m_pos != m_text.size())
            fail();
        return v;
    }

private:
    [[noreturn]] void fail()
    {
        m_realm.throwError(ErrorType::SyntaxError, "Unexpected token in JSON at position " + std::to_string(m_pos));
    }
    void space()
    {
        while (m_pos < m_text.size() && (m_text[m_pos] == ' ' || m_text[m_pos] == '\t' || m_text[m_pos] == '\n' || m_text[m_pos] == '\r'))
            ++m_pos;
    }
    bool literal(const char* word)
    {
        size_t n = std::strlen(word);
        if (m_text.compare(m_pos, n, word) != 0)
            return false;
        m_pos += n;
        return true;
    }
    Value value()
    {
        space();
        if (m_pos >= m_text.size())
            fail();
        char c = m_text[m_pos];
        if (c == '{') {
            ++m_pos;
            Object* o = m_realm.newObject();
            space();
            if (m_pos < m_text.size() && m_text[m_pos] == '}') {
                ++m_pos;
                return Value::object(o);
            }
            for (;;) {
                space();
                if (m_pos >= m_text.size() || m_text[m_pos] != '"')
                    fail();
                std::string key = string();
                space();
                if (m_pos >= m_text.size() || m_text[m_pos] != ':')
                    fail();
                ++m_pos;
                m_realm.defineValue(o, key, value(), true);
                space();
                if (m_pos < m_text.size() && m_text[m_pos] == ',') {
                    ++m_pos;
                    continue;
                }
                if (m_pos < m_text.size() && m_text[m_pos] == '}') {
                    ++m_pos;
                    return Value::object(o);
                }
                fail();
            }
        }
        if (c == '[') {
            ++m_pos;
            std::vector<Value> items;
            space();
            if (m_pos < m_text.size() && m_text[m_pos] == ']') {
                ++m_pos;
                return Value::object(m_realm.newArray());
            }
            for (;;) {
                items.push_back(value());
                space();
                if (m_pos < m_text.size() && m_text[m_pos] == ',') {
                    ++m_pos;
                    continue;
                }
                if (m_pos < m_text.size() && m_text[m_pos] == ']') {
                    ++m_pos;
                    return Value::object(m_realm.newArray(std::move(items)));
                }
                fail();
            }
        }
        if (c == '"')
            return Value::string(string());
        if (literal("true"))
            return Value::boolean(true);
        if (literal("false"))
            return Value::boolean(false);
        if (literal("null"))
            return Value::null();
        size_t start = m_pos;
        if (m_text[m_pos] == '-')
            ++m_pos;
        while (m_pos < m_text.size() && ((m_text[m_pos] >= '0' && m_text[m_pos] <= '9') || m_text[m_pos] == '.' || m_text[m_pos] == 'e'
                                         || m_text[m_pos] == 'E' || m_text[m_pos] == '+' || m_text[m_pos] == '-'))
            ++m_pos;
        if (m_pos == start)
            fail();
        double n = stringToNumber(m_text.substr(start, m_pos - start));
        if (std::isnan(n))
            fail();
        return Value::number(n);
    }
    std::string string()
    {
        ++m_pos; // "
        std::u16string pending; // \u escapes, possibly surrogate pairs
        std::string out;
        auto flush = [&] {
            if (!pending.empty()) {
                out += toUtf8(pending);
                pending.clear();
            }
        };
        while (m_pos < m_text.size()) {
            char c = m_text[m_pos++];
            if (c == '"') {
                flush();
                return out;
            }
            if (static_cast<unsigned char>(c) < 0x20)
                fail();
            if (c != '\\') {
                flush();
                out += c;
                continue;
            }
            if (m_pos >= m_text.size())
                fail();
            char e = m_text[m_pos++];
            if (e == 'u') {
                if (m_pos + 4 > m_text.size())
                    fail();
                unsigned unit = 0;
                for (int k = 0; k < 4; ++k) {
                    char h = m_text[m_pos++];
                    int d = h >= '0' && h <= '9' ? h - '0' : (h | 0x20) >= 'a' && (h | 0x20) <= 'f' ? (h | 0x20) - 'a' + 10 : -1;
                    if (d < 0)
                        fail();
                    unit = unit * 16 + static_cast<unsigned>(d);
                }
                pending += static_cast<char16_t>(unit);
                continue;
            }
            flush();
            switch (e) {
            case '"': out += '"'; break;
            case '\\': out += '\\'; break;
            case '/': out += '/'; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'n': out += '\n'; break;
            case 'r': out += '\r'; break;
            case 't': out += '\t'; break;
            default: fail();
            }
        }
        fail();
    }

    Realm& m_realm;
    const std::string& m_text;
    size_t m_pos = 0;
};

std::string jsonQuote(const std::string& s)
{
    std::string out = "\"";
    for (char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        default:
            if (static_cast<unsigned char>(c) < 0x20) {
                char buffer[8];
                std::snprintf(buffer, sizeof buffer, "\\u%04x", static_cast<unsigned>(static_cast<unsigned char>(c)));
                out += buffer;
            } else {
                out += c;
            }
        }
    }
    return out + "\"";
}

struct JsonWriter {
    Realm& realm;
    Value replacer;
    std::vector<std::string> allowed; // replacer array
    bool hasAllowed = false;
    std::string indent;
    std::vector<Object*> stack;

    // Returns false for values JSON leaves out (undefined, functions, symbols).
    bool write(const Value& holder, const std::string& key, Value v, const std::string& currentIndent, std::string& out)
    {
        if (v.isObject()) {
            Value toJson = realm.get(v, "toJSON");
            if (realm.isCallable(toJson)) {
                Value cargs[] = { Value::string(key) };
                v = realm.call(toJson, v, cargs);
            }
        }
        if (realm.isCallable(replacer)) {
            Value cargs[] = { Value::string(key), v };
            v = realm.call(replacer, holder, cargs);
        }
        if (v.isObject()) {
            Class c = v.asObject()->cls;
            if (c == Class::Number || c == Class::String || c == Class::Boolean)
                v = v.asObject()->internal;
        }
        switch (v.type()) {
        case Type::Null:
            out += "null";
            return true;
        case Type::Boolean:
            out += v.asBoolean() ? "true" : "false";
            return true;
        case Type::Number:
            out += std::isfinite(v.asNumber()) ? numberToString(v.asNumber()) : "null";
            return true;
        case Type::String:
            out += jsonQuote(v.asString());
            return true;
        case Type::Undefined:
        case Type::Symbol:
            return false;
        case Type::Object:
            break;
        }
        Object* o = v.asObject();
        if (o->isCallable())
            return false;
        if (std::find(stack.begin(), stack.end(), o) != stack.end())
            realm.throwError(ErrorType::TypeError, "Converting circular structure to JSON");
        stack.push_back(o);
        std::string inner = currentIndent + indent;
        std::string separator = indent.empty() ? "," : ",\n" + inner;
        std::string open = indent.empty() ? "" : "\n" + inner;
        std::string close = indent.empty() ? "" : "\n" + currentIndent;
        if (o->cls == Class::Array) {
            if (o->elements.empty()) {
                out += "[]";
            } else {
                out += "[" + open;
                for (size_t i = 0; i < o->elements.size(); ++i) {
                    if (i)
                        out += separator;
                    if (!write(v, std::to_string(i), o->elements[i], inner, out))
                        out += "null";
                }
                out += close + "]";
            }
        } else {
            std::vector<std::string> keys = hasAllowed ? allowed : realm.ownKeys(o);
            std::string body;
            bool first = true;
            for (const std::string& k : keys) {
                std::string item = jsonQuote(k) + (indent.empty() ? ":" : ": ");
                if (!write(v, k, realm.get(v, k), inner, item))
                    continue;
                body += (first ? "" : separator) + item;
                first = false;
            }
            out += first ? "{}" : "{" + open + body + close + "}";
        }
        stack.pop_back();
        return true;
    }
};

// --- Dates ---

constexpr double kMsPerDay = 86400000.0;

double thisTime(Realm& r, const Value& self)
{
    if (!self.isObject() || self.asObject()->cls != Class::Date)
        r.throwError(ErrorType::TypeError, "this is not a Date object");
    return self.asObject()->internal.asNumber();
}

std::tm breakDown(double ms, bool utc)
{
    auto seconds = static_cast<std::time_t>(std::floor(ms / 1000));
    std::tm tm {};
    if (utc)
        gmtime_r(&seconds, &tm);
    else
        localtime_r(&seconds, &tm);
    return tm;
}

double fromParts(double year, double month, double day, double hours, double minutes, double seconds, double ms, bool utc)
{
    if (!std::isfinite(year + month + day + hours + minutes + seconds + ms))
        return std::nan("");
    std::tm tm {};
    double y = year + std::floor(month / 12);
    tm.tm_year = static_cast<int>(y) - 1900;
    tm.tm_mon = static_cast<int>(std::fmod(std::fmod(month, 12) + 12, 12));
    tm.tm_mday = 1;
    tm.tm_isdst = -1;
    std::time_t base = utc ? timegm(&tm) : std::mktime(&tm);
    return static_cast<double>(base) * 1000 + (day - 1) * kMsPerDay + hours * 3600000 + minutes * 60000 + seconds * 1000 + ms;
}

double parseDate(const std::string& s)
{
    int y = 0, mo = 1, d = 1, h = 0, mi = 0, sec = 0, ms = 0;
    char zone[16] = {};
    // ISO 8601: 2026-12-01, 2026-12-01T10:20, ...:30.123Z, ...+01:00
    int n = std::sscanf(s.c_str(), "%d-%d-%dT%d:%d:%d.%d%15s", &y, &mo, &d, &h, &mi, &sec, &ms, zone);
    if (n >= 1 && s.size() >= 4 && s[4] == '-') {
        if (n < 7) {
            // Re-read without milliseconds to find the zone.
            n = std::sscanf(s.c_str(), "%d-%d-%dT%d:%d:%d%15s", &y, &mo, &d, &h, &mi, &sec, zone);
            if (n < 7) {
                zone[0] = '\0';
                if (n < 6)
                    std::sscanf(s.c_str(), "%d-%d-%dT%d:%d%15s", &y, &mo, &d, &h, &mi, zone);
            }
        }
        bool dateOnly = s.find('T') == std::string::npos && s.find(' ') == std::string::npos;
        std::string z = zone;
        bool utc = dateOnly || z == "Z" || !z.empty();
        double t = fromParts(y, mo - 1, d, h, mi, sec, ms, utc);
        if (!z.empty() && z != "Z" && (z[0] == '+' || z[0] == '-')) {
            int zh = 0, zm = 0;
            std::sscanf(z.c_str() + 1, "%d:%d", &zh, &zm);
            double offset = (zh * 60 + zm) * 60000.0;
            t += z[0] == '+' ? -offset : offset;
        }
        return t;
    }
    // "Tue, 01 Dec 2026 10:00:00 GMT" or "Dec 1, 2026"
    static const char* months[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    char dayName[8] = {}, monthName[8] = {};
    if (std::sscanf(s.c_str(), "%7[A-Za-z], %d %7s %d %d:%d:%d", dayName, &d, monthName, &y, &h, &mi, &sec) >= 4
        || std::sscanf(s.c_str(), "%7s %d, %d", monthName, &d, &y) == 3) {
        for (int m = 0; m < 12; ++m) {
            if (std::string(monthName).starts_with(months[m]))
                return fromParts(y, m, d, h, mi, sec, 0, s.find("GMT") != std::string::npos || s.find("UTC") != std::string::npos);
        }
    }
    return std::nan("");
}

std::string formatDate(double t, const char* format, bool utc)
{
    if (std::isnan(t))
        return "Invalid Date";
    std::tm tm = breakDown(t, utc);
    char buffer[128];
    std::strftime(buffer, sizeof buffer, format, &tm);
    return buffer;
}

Value makeDate(Realm& r, double t, Object* newTarget)
{
    Object* proto = r.datePrototype;
    if (newTarget) {
        Value p = r.get(Value::object(newTarget), "prototype");
        if (p.isObject())
            proto = p.asObject();
    }
    Object* d = r.make<Object>(Class::Date, proto);
    d->internal = Value::number(std::isfinite(t) && std::abs(t) <= 8.64e15 ? std::trunc(t) : std::nan(""));
    return Value::object(d);
}

double nowMs()
{
    return static_cast<double>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
}

} // namespace

namespace builtins {

void installText(Realm& realm)
{
    Object* global = realm.global;

    // --- String ---
    Function* stringCtor = defineConstructor(realm, "String", 1, realm.stringPrototype, [](Realm& r, const Value&, std::span<const Value> args, Object* newTarget) {
        Value v = args.empty() ? Value::string("") : args[0].isSymbol() && !newTarget ? Value::string(r.toString(r.call(r.get(args[0], "toString"), args[0])))
                                                                                       : Value::string(r.toString(args[0]));
        if (!newTarget)
            return v;
        Object* o = r.toObject(v);
        Value p = r.get(Value::object(newTarget), "prototype");
        if (p.isObject())
            o->proto = p.asObject();
        return Value::object(o);
    });
    realm.method(stringCtor, "fromCharCode", 1, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        std::u16string units;
        for (const Value& v : args)
            units += static_cast<char16_t>(r.toUint32(v) & 0xFFFF);
        return Value::string(toUtf8(units));
    });
    realm.method(stringCtor, "fromCodePoint", 1, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        std::u16string units;
        for (const Value& v : args) {
            double cp = r.toNumber(v);
            if (cp < 0 || cp > 0x10FFFF || cp != std::floor(cp))
                r.throwError(ErrorType::RangeError, "Invalid code point " + r.toString(v));
            auto c = static_cast<uint32_t>(cp);
            if (c >= 0x10000) {
                c -= 0x10000;
                units += static_cast<char16_t>(0xD800 + (c >> 10));
                units += static_cast<char16_t>(0xDC00 + (c & 0x3FF));
            } else {
                units += static_cast<char16_t>(c);
            }
        }
        return Value::string(toUtf8(units));
    });
    realm.method(stringCtor, "raw", 1, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        Value raw = r.get(arg(args, 0), "raw");
        double length = r.toNumber(r.get(raw, "length"));
        std::string out;
        for (double i = 0; i < length; ++i) {
            out += r.toString(r.get(raw, numberToString(i)));
            if (i + 1 < length && static_cast<size_t>(i) + 1 < args.size())
                out += r.toString(args[static_cast<size_t>(i) + 1]);
        }
        return Value::string(out);
    });

    Object* sp = realm.stringPrototype;
    auto valueOf = [](Realm& r, const Value& self, std::span<const Value>, Object*) { return stringValue(r, self, "toString"); };
    realm.method(sp, "toString", 0, valueOf);
    realm.method(sp, "valueOf", 0, valueOf);
    realm.method(sp, "charAt", 1, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        Value s = stringValue(r, self, "charAt");
        double i = r.toIntegerOrInfinity(arg(args, 0));
        const JsString& js = s.jsString();
        if (i < 0 || i >= static_cast<double>(js.length()))
            return Value::string("");
        return slice16(js, static_cast<size_t>(i), static_cast<size_t>(i) + 1);
    });
    realm.method(sp, "at", 1, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        Value s = stringValue(r, self, "at");
        const JsString& js = s.jsString();
        double i = r.toIntegerOrInfinity(arg(args, 0));
        if (i < 0)
            i += static_cast<double>(js.length());
        if (i < 0 || i >= static_cast<double>(js.length()))
            return Value::undefined();
        return slice16(js, static_cast<size_t>(i), static_cast<size_t>(i) + 1);
    });
    realm.method(sp, "charCodeAt", 1, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        Value s = stringValue(r, self, "charCodeAt");
        double i = r.toIntegerOrInfinity(arg(args, 0));
        const JsString& js = s.jsString();
        if (i < 0 || i >= static_cast<double>(js.length()))
            return Value::number(std::nan(""));
        return Value::number(js.unitAt(static_cast<size_t>(i)));
    });
    realm.method(sp, "codePointAt", 1, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        Value s = stringValue(r, self, "codePointAt");
        double i = r.toIntegerOrInfinity(arg(args, 0));
        const JsString& js = s.jsString();
        if (i < 0 || i >= static_cast<double>(js.length()))
            return Value::undefined();
        auto index = static_cast<size_t>(i);
        char16_t unit = js.unitAt(index);
        if (unit >= 0xD800 && unit <= 0xDBFF && index + 1 < js.length()) {
            char16_t low = js.unitAt(index + 1);
            if (low >= 0xDC00 && low <= 0xDFFF)
                return Value::number(0x10000 + ((unit - 0xD800) << 10) + (low - 0xDC00));
        }
        return Value::number(unit);
    });
    realm.method(sp, "indexOf", 1, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        Value s = stringValue(r, self, "indexOf");
        size_t from = clampIndex(r, arg(args, 1), s.jsString().length(), 0);
        size_t at = find16(s.jsString(), r.toString(arg(args, 0)), from);
        return Value::number(at == std::string::npos ? -1 : static_cast<double>(at));
    });
    realm.method(sp, "lastIndexOf", 1, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        Value s = stringValue(r, self, "lastIndexOf");
        double pos = r.toNumber(arg(args, 1));
        size_t from = std::isnan(pos) ? std::string::npos : clampIndex(r, arg(args, 1), s.jsString().length(), 0);
        size_t at = find16(s.jsString(), r.toString(arg(args, 0)), from, true);
        return Value::number(at == std::string::npos ? -1 : static_cast<double>(at));
    });
    realm.method(sp, "includes", 1, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        Value s = stringValue(r, self, "includes");
        if (arg(args, 0).isObject() && arg(args, 0).asObject()->cls == Class::RegExp)
            r.throwError(ErrorType::TypeError, "First argument to String.prototype.includes must not be a regular expression");
        size_t from = clampIndex(r, arg(args, 1), s.jsString().length(), 0);
        return Value::boolean(find16(s.jsString(), r.toString(arg(args, 0)), from) != std::string::npos);
    });
    realm.method(sp, "startsWith", 1, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        Value s = stringValue(r, self, "startsWith");
        std::u16string str = s.jsString().utf16(), prefix = toUtf16(r.toString(arg(args, 0)));
        size_t from = clampIndex(r, arg(args, 1), str.size(), 0);
        return Value::boolean(str.compare(from, prefix.size(), prefix) == 0 && from + prefix.size() <= str.size());
    });
    realm.method(sp, "endsWith", 1, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        Value s = stringValue(r, self, "endsWith");
        std::u16string str = s.jsString().utf16(), suffix = toUtf16(r.toString(arg(args, 0)));
        size_t end = clampIndex(r, arg(args, 1), str.size(), str.size());
        return Value::boolean(end >= suffix.size() && str.compare(end - suffix.size(), suffix.size(), suffix) == 0);
    });
    realm.method(sp, "slice", 2, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        Value s = stringValue(r, self, "slice");
        size_t len = s.jsString().length();
        return slice16(s.jsString(), relative(r, arg(args, 0), len, 0), relative(r, arg(args, 1), len, len));
    });
    realm.method(sp, "substring", 2, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        Value s = stringValue(r, self, "substring");
        size_t len = s.jsString().length();
        size_t a = clampIndex(r, arg(args, 0), len, 0), b = clampIndex(r, arg(args, 1), len, len);
        return slice16(s.jsString(), std::min(a, b), std::max(a, b));
    });
    realm.method(sp, "substr", 2, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        Value s = stringValue(r, self, "substr");
        size_t len = s.jsString().length();
        size_t start = relative(r, arg(args, 0), len, 0);
        double count = arg(args, 1).isUndefined() ? static_cast<double>(len) : r.toIntegerOrInfinity(arg(args, 1));
        size_t end = static_cast<size_t>(std::clamp(static_cast<double>(start) + count, static_cast<double>(start), static_cast<double>(len)));
        return slice16(s.jsString(), start, end);
    });
    auto caseMethod = [](bool upper) {
        return [upper](Realm& r, const Value& self, std::span<const Value>, Object*) {
            Value s = stringValue(r, self, upper ? "toUpperCase" : "toLowerCase");
            if (s.jsString().isAscii()) {
                std::string out = s.asString();
                for (char& c : out)
                    c = static_cast<char>(upper ? (c >= 'a' && c <= 'z' ? c - 32 : c) : (c >= 'A' && c <= 'Z' ? c + 32 : c));
                return Value::string(std::move(out));
            }
            return Value::string(toUtf8(changeCase(s.jsString().utf16(), upper)));
        };
    };
    realm.method(sp, "toUpperCase", 0, caseMethod(true));
    realm.method(sp, "toLowerCase", 0, caseMethod(false));
    realm.method(sp, "toLocaleUpperCase", 0, caseMethod(true));
    realm.method(sp, "toLocaleLowerCase", 0, caseMethod(false));
    auto trimMethod = [](bool start, bool end) {
        return [start, end](Realm& r, const Value& self, std::span<const Value>, Object*) {
            Value s = stringValue(r, self, "trim");
            const JsString& js = s.jsString();
            size_t a = 0, b = js.length();
            while (start && a < b && isJsSpace(js.unitAt(a)))
                ++a;
            while (end && b > a && isJsSpace(js.unitAt(b - 1)))
                --b;
            return slice16(js, a, b);
        };
    };
    realm.method(sp, "trim", 0, trimMethod(true, true));
    realm.method(sp, "trimStart", 0, trimMethod(true, false));
    realm.method(sp, "trimEnd", 0, trimMethod(false, true));
    realm.defineValue(sp, "trimLeft", realm.get(Value::object(sp), "trimStart"));
    realm.defineValue(sp, "trimRight", realm.get(Value::object(sp), "trimEnd"));
    auto padMethod = [](bool atStart) {
        return [atStart](Realm& r, const Value& self, std::span<const Value> args, Object*) {
            Value s = stringValue(r, self, "padStart");
            std::u16string str = s.jsString().utf16();
            double target = r.toIntegerOrInfinity(arg(args, 0));
            std::u16string fill = arg(args, 1).isUndefined() ? u" " : toUtf16(r.toString(arg(args, 1)));
            if (target <= static_cast<double>(str.size()) || fill.empty())
                return s;
            size_t needed = static_cast<size_t>(target) - str.size();
            std::u16string pad;
            while (pad.size() < needed)
                pad += fill;
            pad.resize(needed);
            return Value::string(toUtf8(atStart ? pad + str : str + pad));
        };
    };
    realm.method(sp, "padStart", 2, padMethod(true));
    realm.method(sp, "padEnd", 2, padMethod(false));
    realm.method(sp, "repeat", 1, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        Value s = stringValue(r, self, "repeat");
        double n = r.toIntegerOrInfinity(arg(args, 0));
        if (n < 0 || std::isinf(n) || n * static_cast<double>(s.asString().size()) > 1e8)
            r.throwError(ErrorType::RangeError, "Invalid count value");
        std::string out;
        out.reserve(s.asString().size() * static_cast<size_t>(n));
        for (double i = 0; i < n; ++i)
            out += s.asString();
        return Value::string(std::move(out));
    });
    realm.method(sp, "concat", 1, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        std::string out = stringValue(r, self, "concat").asString();
        for (const Value& v : args)
            out += r.toString(v);
        return Value::string(std::move(out));
    });
    realm.method(sp, "split", 2, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        Value s = stringValue(r, self, "split");
        Value separator = arg(args, 0);
        if (separator.isObject()) {
            Value method = r.get(separator, "\x01split");
            if (r.isCallable(method)) {
                Value cargs[] = { s, arg(args, 1) };
                return r.call(method, separator, cargs);
            }
        }
        double limit = arg(args, 1).isUndefined() ? 4294967295.0 : static_cast<double>(r.toUint32(arg(args, 1)));
        std::vector<Value> out;
        if (limit == 0)
            return Value::object(r.newArray());
        if (separator.isUndefined())
            return Value::object(r.newArray({ s }));
        std::string sep = r.toString(separator);
        const JsString& js = s.jsString();
        if (sep.empty()) {
            for (size_t i = 0; i < js.length() && static_cast<double>(out.size()) < limit; ++i)
                out.push_back(slice16(js, i, i + 1));
            return Value::object(r.newArray(std::move(out)));
        }
        const std::string& str = s.asString();
        size_t pos = 0;
        for (;;) {
            size_t at = str.find(sep, pos);
            if (at == std::string::npos || static_cast<double>(out.size()) >= limit)
                break;
            out.push_back(Value::string(str.substr(pos, at - pos)));
            pos = at + sep.size();
        }
        if (static_cast<double>(out.size()) < limit)
            out.push_back(Value::string(str.substr(pos)));
        return Value::object(r.newArray(std::move(out)));
    });
    realm.method(sp, "replace", 2, [](Realm& r, const Value& self, std::span<const Value> args, Object*) { return replaceString(r, self, args, false); });
    realm.method(sp, "replaceAll", 2, [](Realm& r, const Value& self, std::span<const Value> args, Object*) { return replaceString(r, self, args, true); });
    realm.method(sp, "localeCompare", 1, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        std::u16string a = changeCase(toUtf16(stringValue(r, self, "localeCompare").asString()), false);
        std::u16string b = changeCase(toUtf16(r.toString(arg(args, 0))), false);
        int c = a.compare(b);
        if (c == 0)
            c = toUtf16(stringValue(r, self, "localeCompare").asString()).compare(toUtf16(r.toString(arg(args, 0))));
        return Value::number(c < 0 ? -1 : c > 0 ? 1 : 0);
    });
    realm.method(sp, "normalize", 0, [](Realm& r, const Value& self, std::span<const Value>, Object*) { return stringValue(r, self, "normalize"); });
    realm.method(sp, realm.symbolIterator, 0, [](Realm& r, const Value& self, std::span<const Value>, Object*) {
        return r.makeIterator(stringValue(r, self, "[Symbol.iterator]"), Iterator::Kind::Values);
    });
    for (const char* name : { "match", "matchAll", "search" }) {
        std::string method = name;
        realm.method(sp, name, 1, [method](Realm& r, const Value& self, std::span<const Value> args, Object*) {
            Value s = stringValue(r, self, method.c_str());
            Value pattern = arg(args, 0);
            if (!pattern.isObject() || pattern.asObject()->cls != Class::RegExp) {
                Value ctor = r.get(Value::object(r.global), "RegExp");
                Value cargs[] = { pattern.isUndefined() ? Value::string("(?:)") : pattern, Value::string(method == "matchAll" ? "g" : "") };
                pattern = r.construct(ctor, cargs);
            }
            Value fn = r.get(pattern, "\x01" + method);
            if (!r.isCallable(fn))
                r.throwError(ErrorType::TypeError, "regular expressions are not supported yet");
            Value cargs[] = { s };
            return r.call(fn, pattern, cargs);
        });
    }

    // --- Number ---
    Function* numberCtor = defineConstructor(realm, "Number", 1, realm.numberPrototype, [](Realm& r, const Value&, std::span<const Value> args, Object* newTarget) {
        Value v = Value::number(args.empty() ? 0 : r.toNumber(args[0]));
        if (!newTarget)
            return v;
        Object* o = r.toObject(v);
        Value p = r.get(Value::object(newTarget), "prototype");
        if (p.isObject())
            o->proto = p.asObject();
        return Value::object(o);
    });
    realm.defineValue(numberCtor, "MAX_SAFE_INTEGER", Value::number(9007199254740991.0));
    realm.defineValue(numberCtor, "MIN_SAFE_INTEGER", Value::number(-9007199254740991.0));
    realm.defineValue(numberCtor, "EPSILON", Value::number(2.220446049250313e-16));
    realm.defineValue(numberCtor, "MAX_VALUE", Value::number(1.7976931348623157e308));
    realm.defineValue(numberCtor, "MIN_VALUE", Value::number(5e-324));
    realm.defineValue(numberCtor, "POSITIVE_INFINITY", Value::number(INFINITY));
    realm.defineValue(numberCtor, "NEGATIVE_INFINITY", Value::number(-INFINITY));
    realm.defineValue(numberCtor, "NaN", Value::number(std::nan("")));
    realm.method(numberCtor, "isInteger", 1, [](Realm&, const Value&, std::span<const Value> args, Object*) {
        Value v = arg(args, 0);
        return Value::boolean(v.isNumber() && std::isfinite(v.asNumber()) && v.asNumber() == std::trunc(v.asNumber()));
    });
    realm.method(numberCtor, "isSafeInteger", 1, [](Realm&, const Value&, std::span<const Value> args, Object*) {
        Value v = arg(args, 0);
        return Value::boolean(v.isNumber() && std::isfinite(v.asNumber()) && v.asNumber() == std::trunc(v.asNumber()) && std::abs(v.asNumber()) <= 9007199254740991.0);
    });
    realm.method(numberCtor, "isFinite", 1, [](Realm&, const Value&, std::span<const Value> args, Object*) {
        return Value::boolean(arg(args, 0).isNumber() && std::isfinite(arg(args, 0).asNumber()));
    });
    realm.method(numberCtor, "isNaN", 1, [](Realm&, const Value&, std::span<const Value> args, Object*) {
        return Value::boolean(arg(args, 0).isNumber() && std::isnan(arg(args, 0).asNumber()));
    });
    Function* parseFloatFn = realm.method(global, "parseFloat", 1, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        return Value::number(parseFloatImpl(r.toString(arg(args, 0))));
    });
    Function* parseIntFn = realm.method(global, "parseInt", 2, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        return Value::number(parseIntImpl(r, r.toString(arg(args, 0)), arg(args, 1)));
    });
    realm.defineValue(numberCtor, "parseFloat", Value::object(parseFloatFn));
    realm.defineValue(numberCtor, "parseInt", Value::object(parseIntFn));
    realm.method(global, "isNaN", 1, [](Realm& r, const Value&, std::span<const Value> args, Object*) { return Value::boolean(std::isnan(r.toNumber(arg(args, 0)))); });
    realm.method(global, "isFinite", 1, [](Realm& r, const Value&, std::span<const Value> args, Object*) { return Value::boolean(std::isfinite(r.toNumber(arg(args, 0)))); });

    Object* np = realm.numberPrototype;
    realm.method(np, "toString", 1, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        double n = thisNumber(r, self, "toString");
        int radix = arg(args, 0).isUndefined() ? 10 : r.toInt32(arg(args, 0));
        if (radix < 2 || radix > 36)
            r.throwError(ErrorType::RangeError, "toString() radix must be between 2 and 36");
        return Value::string(radix == 10 ? numberToString(n) : toRadix(n, radix));
    });
    realm.method(np, "toFixed", 1, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        double n = thisNumber(r, self, "toFixed");
        double digits = r.toIntegerOrInfinity(arg(args, 0));
        if (digits < 0 || digits > 100)
            r.throwError(ErrorType::RangeError, "toFixed() digits argument must be between 0 and 100");
        if (!std::isfinite(n) || std::abs(n) >= 1e21)
            return Value::string(numberToString(n));
        char buffer[160];
        std::snprintf(buffer, sizeof buffer, "%.*f", static_cast<int>(digits), n);
        std::string out = buffer;
        if (out.starts_with("-") && out.find_first_not_of("-0.") == std::string::npos)
            out = out.substr(1); // (-0.001).toFixed(2) is "0.00"
        return Value::string(out);
    });
    realm.method(np, "toPrecision", 1, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        double n = thisNumber(r, self, "toPrecision");
        if (arg(args, 0).isUndefined() || !std::isfinite(n))
            return Value::string(numberToString(n));
        double p = r.toIntegerOrInfinity(arg(args, 0));
        if (p < 1 || p > 100)
            r.throwError(ErrorType::RangeError, "toPrecision() argument must be between 1 and 100");
        int e = n == 0 ? 0 : static_cast<int>(std::floor(std::log10(std::abs(n))));
        char buffer[160];
        if (e < -6 || e >= static_cast<int>(p)) {
            std::snprintf(buffer, sizeof buffer, "%.*e", static_cast<int>(p) - 1, n);
            std::string s = buffer;
            size_t at = s.find('e');
            int exponent = std::stoi(s.substr(at + 1));
            return Value::string(s.substr(0, at) + "e" + (exponent >= 0 ? "+" : "-") + std::to_string(std::abs(exponent)));
        }
        std::snprintf(buffer, sizeof buffer, "%.*f", std::max(0, static_cast<int>(p) - 1 - e), n);
        return Value::string(buffer);
    });
    realm.method(np, "toExponential", 1, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        double n = thisNumber(r, self, "toExponential");
        char buffer[160];
        if (arg(args, 0).isUndefined())
            std::snprintf(buffer, sizeof buffer, "%e", n);
        else
            std::snprintf(buffer, sizeof buffer, "%.*e", static_cast<int>(std::clamp(r.toIntegerOrInfinity(arg(args, 0)), 0.0, 100.0)), n);
        std::string s = buffer;
        size_t at = s.find('e');
        int exponent = std::stoi(s.substr(at + 1));
        return Value::string(s.substr(0, at) + "e" + (exponent >= 0 ? "+" : "-") + std::to_string(std::abs(exponent)));
    });
    realm.method(np, "valueOf", 0, [](Realm& r, const Value& self, std::span<const Value>, Object*) { return Value::number(thisNumber(r, self, "valueOf")); });
    realm.method(np, "toLocaleString", 0, [](Realm& r, const Value& self, std::span<const Value>, Object*) {
        double n = thisNumber(r, self, "toLocaleString");
        if (!std::isfinite(n))
            return Value::string(numberToString(n));
        return Value::string(withThousands(n, 3));
    });

    // --- Boolean ---
    defineConstructor(realm, "Boolean", 1, realm.booleanPrototype, [](Realm& r, const Value&, std::span<const Value> args, Object* newTarget) {
        Value v = Value::boolean(r.toBoolean(arg(args, 0)));
        if (!newTarget)
            return v;
        return Value::object(r.toObject(v));
    });
    auto thisBoolean = [](Realm& r, const Value& self) {
        if (self.isBoolean())
            return self.asBoolean();
        if (self.isObject() && self.asObject()->cls == Class::Boolean)
            return self.asObject()->internal.asBoolean();
        r.throwError(ErrorType::TypeError, "not a boolean");
    };
    realm.method(realm.booleanPrototype, "toString", 0, [thisBoolean](Realm& r, const Value& self, std::span<const Value>, Object*) {
        return Value::string(thisBoolean(r, self) ? "true" : "false");
    });
    realm.method(realm.booleanPrototype, "valueOf", 0, [thisBoolean](Realm& r, const Value& self, std::span<const Value>, Object*) {
        return Value::boolean(thisBoolean(r, self));
    });

    // --- Math ---
    Object* math = realm.newObject();
    realm.defineValue(global, "Math", Value::object(math));
    realm.defineValue(math, realm.symbolToStringTag, Value::string("Math"));
    struct Constant {
        const char* name;
        double value;
    };
    for (Constant c : { Constant { "PI", 3.141592653589793 }, Constant { "E", 2.718281828459045 }, Constant { "LN2", 0.6931471805599453 },
                        Constant { "LN10", 2.302585092994046 }, Constant { "LOG2E", 1.4426950408889634 }, Constant { "LOG10E", 0.4342944819032518 },
                        Constant { "SQRT2", 1.4142135623730951 }, Constant { "SQRT1_2", 0.7071067811865476 } })
        realm.defineValue(math, c.name, Value::number(c.value));
    struct Unary {
        const char* name;
        double (*fn)(double);
    };
    for (Unary u : { Unary { "abs", [](double x) { return std::abs(x); } }, Unary { "floor", [](double x) { return std::floor(x); } },
                     Unary { "ceil", [](double x) { return std::ceil(x); } }, Unary { "trunc", [](double x) { return std::trunc(x); } },
                     Unary { "sqrt", [](double x) { return std::sqrt(x); } }, Unary { "cbrt", [](double x) { return std::cbrt(x); } },
                     Unary { "exp", [](double x) { return std::exp(x); } }, Unary { "expm1", [](double x) { return std::expm1(x); } },
                     Unary { "log", [](double x) { return std::log(x); } }, Unary { "log2", [](double x) { return std::log2(x); } },
                     Unary { "log10", [](double x) { return std::log10(x); } }, Unary { "log1p", [](double x) { return std::log1p(x); } },
                     Unary { "sin", [](double x) { return std::sin(x); } }, Unary { "cos", [](double x) { return std::cos(x); } },
                     Unary { "tan", [](double x) { return std::tan(x); } }, Unary { "asin", [](double x) { return std::asin(x); } },
                     Unary { "acos", [](double x) { return std::acos(x); } }, Unary { "atan", [](double x) { return std::atan(x); } },
                     Unary { "sinh", [](double x) { return std::sinh(x); } }, Unary { "cosh", [](double x) { return std::cosh(x); } },
                     Unary { "tanh", [](double x) { return std::tanh(x); } }, Unary { "asinh", [](double x) { return std::asinh(x); } },
                     Unary { "acosh", [](double x) { return std::acosh(x); } }, Unary { "atanh", [](double x) { return std::atanh(x); } },
                     Unary { "fround", [](double x) { return static_cast<double>(static_cast<float>(x)); } },
                     Unary { "sign", [](double x) { return std::isnan(x) ? x : x > 0 ? 1.0 : x < 0 ? -1.0 : x; } },
                     Unary { "round", [](double x) { return std::isfinite(x) ? std::floor(x + 0.5) : x; } } }) {
        auto fn = u.fn;
        realm.method(math, u.name, 1, [fn](Realm& r, const Value&, std::span<const Value> args, Object*) { return Value::number(fn(r.toNumber(arg(args, 0)))); });
    }
    realm.method(math, "pow", 2, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        return Value::number(std::pow(r.toNumber(arg(args, 0)), r.toNumber(arg(args, 1))));
    });
    realm.method(math, "atan2", 2, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        return Value::number(std::atan2(r.toNumber(arg(args, 0)), r.toNumber(arg(args, 1))));
    });
    realm.method(math, "hypot", 2, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        double sum = 0;
        for (const Value& v : args) {
            double x = r.toNumber(v);
            sum += x * x;
        }
        return Value::number(std::sqrt(sum));
    });
    realm.method(math, "imul", 2, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        return Value::number(static_cast<double>(static_cast<int32_t>(r.toUint32(arg(args, 0)) * r.toUint32(arg(args, 1)))));
    });
    realm.method(math, "clz32", 1, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        uint32_t x = r.toUint32(arg(args, 0));
        return Value::number(x == 0 ? 32 : __builtin_clz(x));
    });
    auto minMax = [](bool isMax) {
        return [isMax](Realm& r, const Value&, std::span<const Value> args, Object*) {
            double result = isMax ? -INFINITY : INFINITY;
            for (const Value& v : args) {
                double x = r.toNumber(v);
                if (std::isnan(x))
                    return Value::number(x);
                result = isMax ? std::max(result, x) : std::min(result, x);
            }
            return Value::number(result);
        };
    };
    realm.method(math, "max", 2, minMax(true));
    realm.method(math, "min", 2, minMax(false));
    auto rng = std::make_shared<std::mt19937_64>(std::random_device {}());
    realm.method(math, "random", 0, [rng](Realm&, const Value&, std::span<const Value>, Object*) {
        return Value::number(std::uniform_real_distribution<double>(0.0, 1.0)(*rng));
    });

    // --- JSON ---
    Object* json = realm.newObject();
    realm.defineValue(global, "JSON", Value::object(json));
    realm.method(json, "parse", 2, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        std::string text = r.toString(arg(args, 0));
        Value result = JsonParser(r, text).parse();
        Value reviver = arg(args, 1);
        if (!r.isCallable(reviver))
            return result;
        std::function<Value(const Value&, const std::string&)> walk = [&](const Value& holder, const std::string& key) -> Value {
            Value v = r.get(holder, key);
            if (v.isObject()) {
                for (const std::string& k : r.ownKeys(v.asObject())) {
                    Value revived = walk(v, k);
                    if (revived.isUndefined())
                        r.deleteProperty(v.asObject(), k);
                    else
                        r.set(v, k, revived);
                }
            }
            Value cargs[] = { Value::string(key), v };
            return r.call(reviver, holder, cargs);
        };
        Object* root = r.newObject();
        r.defineValue(root, "", result, true);
        return walk(Value::object(root), "");
    });
    realm.method(json, "stringify", 3, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        JsonWriter writer { r, arg(args, 1), {}, false, {}, {} };
        if (arg(args, 1).isObject() && arg(args, 1).asObject()->cls == Class::Array) {
            writer.hasAllowed = true;
            for (const Value& v : arg(args, 1).asObject()->elements)
                writer.allowed.push_back(r.toString(v));
        }
        Value space = arg(args, 2);
        if (space.isNumber())
            writer.indent = std::string(static_cast<size_t>(std::clamp(space.asNumber(), 0.0, 10.0)), ' ');
        else if (space.isString())
            writer.indent = space.asString().substr(0, 10);
        std::string out;
        Object* holder = r.newObject();
        r.defineValue(holder, "", arg(args, 0), true);
        if (!writer.write(Value::object(holder), "", arg(args, 0), "", out))
            return Value::undefined();
        return Value::string(std::move(out));
    });
    realm.defineValue(json, realm.symbolToStringTag, Value::string("JSON"));

    // --- Date ---
    Function* dateCtor = defineConstructor(realm, "Date", 7, realm.datePrototype, [](Realm& r, const Value&, std::span<const Value> args, Object* newTarget) {
        if (!newTarget)
            return Value::string(formatDate(nowMs(), "%a %b %d %Y %H:%M:%S GMT%z", false));
        if (args.empty())
            return makeDate(r, nowMs(), newTarget);
        if (args.size() == 1) {
            Value v = args[0];
            if (v.isObject() && v.asObject()->cls == Class::Date)
                return makeDate(r, v.asObject()->internal.asNumber(), newTarget);
            Value p = r.toPrimitive(v);
            if (p.isString())
                return makeDate(r, parseDate(p.asString()), newTarget);
            return makeDate(r, r.toNumber(p), newTarget);
        }
        double parts[7] = { 0, 0, 1, 0, 0, 0, 0 };
        for (size_t i = 0; i < 7 && i < args.size(); ++i)
            parts[i] = r.toNumber(args[i]);
        if (parts[0] >= 0 && parts[0] <= 99)
            parts[0] += 1900;
        return makeDate(r, fromParts(parts[0], parts[1], parts[2], parts[3], parts[4], parts[5], parts[6], false), newTarget);
    });
    realm.method(dateCtor, "now", 0, [](Realm&, const Value&, std::span<const Value>, Object*) { return Value::number(nowMs()); });
    realm.method(dateCtor, "parse", 1, [](Realm& r, const Value&, std::span<const Value> args, Object*) { return Value::number(parseDate(r.toString(arg(args, 0)))); });
    realm.method(dateCtor, "UTC", 7, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        double parts[7] = { 0, 0, 1, 0, 0, 0, 0 };
        for (size_t i = 0; i < 7 && i < args.size(); ++i)
            parts[i] = r.toNumber(args[i]);
        if (parts[0] >= 0 && parts[0] <= 99)
            parts[0] += 1900;
        return Value::number(fromParts(parts[0], parts[1], parts[2], parts[3], parts[4], parts[5], parts[6], true));
    });
    Object* dp = realm.datePrototype;
    auto getTime = [](Realm& r, const Value& self, std::span<const Value>, Object*) { return Value::number(thisTime(r, self)); };
    realm.method(dp, "getTime", 0, getTime);
    realm.method(dp, "valueOf", 0, getTime);
    struct Getter {
        const char* name;
        int field; // 0 year 1 month 2 date 3 day 4 hours 5 minutes 6 seconds 7 ms
    };
    for (bool utc : { false, true }) {
        for (Getter g : { Getter { "FullYear", 0 }, Getter { "Month", 1 }, Getter { "Date", 2 }, Getter { "Day", 3 }, Getter { "Hours", 4 },
                          Getter { "Minutes", 5 }, Getter { "Seconds", 6 }, Getter { "Milliseconds", 7 } }) {
            int field = g.field;
            std::string name = std::string(utc ? "getUTC" : "get") + g.name;
            realm.method(dp, name, 0, [field, utc](Realm& r, const Value& self, std::span<const Value>, Object*) {
                double t = thisTime(r, self);
                if (std::isnan(t))
                    return Value::number(t);
                if (field == 7)
                    return Value::number(std::fmod(std::fmod(t, 1000) + 1000, 1000));
                std::tm tm = breakDown(t, utc);
                int values[] = { tm.tm_year + 1900, tm.tm_mon, tm.tm_mday, tm.tm_wday, tm.tm_hour, tm.tm_min, tm.tm_sec };
                return Value::number(values[field]);
            });
        }
    }
    realm.method(dp, "getYear", 0, [](Realm& r, const Value& self, std::span<const Value>, Object*) {
        return Value::number(breakDown(thisTime(r, self), false).tm_year);
    });
    realm.method(dp, "getTimezoneOffset", 0, [](Realm& r, const Value& self, std::span<const Value>, Object*) {
        double t = thisTime(r, self);
        std::tm local = breakDown(t, false);
        return Value::number(-static_cast<double>(local.tm_gmtoff) / 60);
    });
    realm.method(dp, "setTime", 1, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        thisTime(r, self);
        double t = r.toNumber(arg(args, 0));
        self.asObject()->internal = Value::number(t);
        return Value::number(t);
    });
    struct Setter {
        const char* name;
        int field; // as above (no day)
    };
    for (bool utc : { false, true }) {
        for (Setter s : { Setter { "FullYear", 0 }, Setter { "Month", 1 }, Setter { "Date", 2 }, Setter { "Hours", 4 }, Setter { "Minutes", 5 },
                          Setter { "Seconds", 6 }, Setter { "Milliseconds", 7 } }) {
            int field = s.field;
            std::string name = std::string(utc ? "setUTC" : "set") + s.name;
            realm.method(dp, name, 1, [field, utc](Realm& r, const Value& self, std::span<const Value> args, Object*) {
                double t = thisTime(r, self);
                if (std::isnan(t))
                    t = 0;
                std::tm tm = breakDown(t, utc);
                double parts[] = { static_cast<double>(tm.tm_year + 1900), static_cast<double>(tm.tm_mon), static_cast<double>(tm.tm_mday), 0,
                                   static_cast<double>(tm.tm_hour), static_cast<double>(tm.tm_min), static_cast<double>(tm.tm_sec),
                                   std::fmod(std::fmod(t, 1000) + 1000, 1000) };
                // Extra arguments set the following fields (setHours(h, m, s, ms)).
                int f = field;
                for (size_t i = 0; i < args.size() && f <= 7; ++i, ++f) {
                    if (f == 3)
                        ++f;
                    parts[f] = r.toNumber(args[i]);
                }
                double result = fromParts(parts[0], parts[1], parts[2], parts[4], parts[5], parts[6], parts[7], utc);
                self.asObject()->internal = Value::number(result);
                return Value::number(result);
            });
        }
    }
    realm.method(dp, "toISOString", 0, [](Realm& r, const Value& self, std::span<const Value>, Object*) {
        double t = thisTime(r, self);
        if (std::isnan(t))
            r.throwError(ErrorType::RangeError, "Invalid time value");
        char ms[8];
        std::snprintf(ms, sizeof ms, ".%03d", static_cast<int>(std::fmod(std::fmod(t, 1000) + 1000, 1000)));
        return Value::string(formatDate(t, "%Y-%m-%dT%H:%M:%S", true) + ms + "Z");
    });
    realm.method(dp, "toJSON", 1, [](Realm& r, const Value& self, std::span<const Value>, Object*) {
        double t = thisTime(r, self);
        return std::isnan(t) ? Value::null() : r.call(r.get(self, "toISOString"), self);
    });
    struct Format {
        const char* name;
        const char* format;
        bool utc;
    };
    for (Format f : { Format { "toString", "%a %b %d %Y %H:%M:%S GMT%z", false }, Format { "toDateString", "%a %b %d %Y", false },
                      Format { "toTimeString", "%H:%M:%S GMT%z", false }, Format { "toUTCString", "%a, %d %b %Y %H:%M:%S GMT", true },
                      Format { "toGMTString", "%a, %d %b %Y %H:%M:%S GMT", true }, Format { "toLocaleDateString", "%-m/%-d/%Y", false },
                      Format { "toLocaleTimeString", "%-I:%M:%S %p", false }, Format { "toLocaleString", "%-m/%-d/%Y, %-I:%M:%S %p", false } }) {
        std::string format = f.format;
        bool utc = f.utc;
        realm.method(dp, f.name, 0, [format, utc](Realm& r, const Value& self, std::span<const Value>, Object*) {
            return Value::string(formatDate(thisTime(r, self), format.c_str(), utc));
        });
    }
    realm.method(dp, realm.symbolToPrimitive, 1, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        std::string hint = r.toString(arg(args, 0));
        if (hint == "number")
            return Value::number(thisTime(r, self));
        return r.call(r.get(self, "toString"), self);
    });
}

} // namespace builtins

} // namespace talon::js
