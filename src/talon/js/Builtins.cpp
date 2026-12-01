// The built-in library, part 1: Object, Function, Array, iterators,
// Symbol, errors, Map/Set, Reflect, console and global functions.

#include "talon/js/Builtins.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_map>

namespace talon::js {

using builtins::arg;

namespace builtins {

Function* defineConstructor(Realm& realm, const std::string& name, int length, Object* prototype, NativeFunction fn)
{
    Function* ctor = realm.newFunction(name, length, std::move(fn), true);
    Property p;
    p.value = Value::object(prototype);
    p.writable = false;
    p.enumerable = false;
    p.configurable = false;
    ctor->properties.set("prototype", p);
    realm.defineValue(prototype, "constructor", Value::object(ctor));
    realm.defineValue(realm.global, name, Value::object(ctor));
    return ctor;
}

Value iteratorResult(Realm& realm, Value value, bool done)
{
    Object* r = realm.newObject();
    Property v;
    v.value = std::move(value);
    r->properties.set("value", v);
    Property d;
    d.value = Value::boolean(done);
    r->properties.set("done", d);
    return Value::object(r);
}

namespace {
std::string quoteString(const std::string& s)
{
    std::string out = "'";
    for (char c : s) {
        if (c == '\'' || c == '\\')
            out += '\\';
        if (c == '\n') {
            out += "\\n";
            continue;
        }
        out += c;
    }
    return out + "'";
}
} // namespace

std::string inspect(Realm& realm, const Value& v, int depth)
{
    switch (v.type()) {
    case Type::String:
        return depth == 0 ? v.asString() : quoteString(v.asString());
    case Type::Symbol:
        return "Symbol(" + v.asString().substr(v.asString().find(':', 1) + 1) + ")";
    case Type::Object:
        break;
    default:
        return realm.toString(v);
    }
    Object* o = v.asObject();
    if (o->isCallable())
        return "[Function: " + realm.toString(realm.getProperty(o, "name", v)) + "]";
    if (o->cls == Class::Error) {
        Value stack = realm.getProperty(o, "stack", v);
        return stack.isString() ? stack.asString() : realm.toString(v);
    }
    if (o->cls == Class::Date || o->cls == Class::RegExp)
        return realm.toString(v);
    if (depth > 2)
        return o->cls == Class::Array ? "[Array]" : "[Object]";
    std::string out;
    if (o->cls == Class::Array) {
        if (o->elements.empty())
            return "[]";
        out = "[ ";
        for (size_t i = 0; i < o->elements.size() && i < 100; ++i)
            out += (i ? ", " : "") + inspect(realm, o->elements[i], depth + 1);
        if (o->elements.size() > 100)
            out += ", ... " + std::to_string(o->elements.size() - 100) + " more items";
        return out + " ]";
    }
    if (o->cls == Class::Map || o->cls == Class::Set) {
        auto* c = static_cast<Collection*>(o);
        out = (o->cls == Class::Map ? "Map(" : "Set(") + std::to_string(c->live) + ") {";
        bool first = true;
        for (size_t i = 0; i < c->entries.size(); ++i) {
            if (c->removed[i])
                continue;
            out += (first ? " " : ", ") + inspect(realm, c->entries[i].first, depth + 1);
            if (o->cls == Class::Map)
                out += " => " + inspect(realm, c->entries[i].second, depth + 1);
            first = false;
        }
        return out + (first ? "}" : " }");
    }
    auto keys = realm.ownKeys(o);
    if (keys.empty())
        return "{}";
    out = "{ ";
    for (size_t i = 0; i < keys.size() && i < 50; ++i) {
        const Property* p = o->properties.find(keys[i]);
        out += (i ? ", " : "") + keys[i] + ": " + (p && p->accessor ? "[Getter/Setter]" : inspect(realm, realm.getProperty(o, keys[i], v), depth + 1));
    }
    return out + " }";
}

} // namespace builtins

namespace {

// Arrays and array-likes: the elements as values.
std::vector<Value> elementsOf(Realm& realm, const Value& v)
{
    if (v.isObject() && (v.asObject()->cls == Class::Array || v.asObject()->cls == Class::Arguments))
        return v.asObject()->elements;
    std::vector<Value> out;
    if (v.isString()) {
        const JsString& s = v.jsString();
        for (size_t i = 0; i < s.length(); ++i)
            out.push_back(realm.get(v, std::to_string(i)));
        return out;
    }
    if (!v.isObject())
        return out;
    double length = realm.toIntegerOrInfinity(realm.get(v, "length"));
    for (double i = 0; i < length && i < 1e7; ++i)
        out.push_back(realm.get(v, numberToString(i)));
    return out;
}

void flattenInto(const std::vector<Value>& items, double depth, std::vector<Value>& out)
{
    for (const Value& v : items) {
        if (depth > 0 && v.isObject() && v.asObject()->cls == Class::Array)
            flattenInto(v.asObject()->elements, depth - 1, out);
        else
            out.push_back(v);
    }
}

Object* thisArray(Realm& realm, const Value& thisValue, const char* method)
{
    if (!thisValue.isObject() || (thisValue.asObject()->cls != Class::Array && thisValue.asObject()->cls != Class::Arguments))
        realm.throwError(ErrorType::TypeError, std::string("Array.prototype.") + method + " needs an array");
    return thisValue.asObject();
}

// Relative index helpers (slice, splice, at...).
size_t relativeIndex(Realm& realm, const Value& v, size_t length, size_t fallback)
{
    if (v.isUndefined())
        return fallback;
    double n = realm.toIntegerOrInfinity(v);
    auto len = static_cast<double>(length);
    if (n < 0)
        n = std::max(0.0, len + n);
    return static_cast<size_t>(std::min(n, len));
}

Value callback(Realm& realm, std::span<const Value> args, const char* method)
{
    Value fn = arg(args, 0);
    if (!realm.isCallable(fn))
        realm.throwError(ErrorType::TypeError, realm.describe(fn) + " is not a function (in " + method + ")");
    return fn;
}

// Map/Set key fingerprints (SameValueZero).
std::string fingerprint(const Value& v)
{
    char buffer[40];
    switch (v.type()) {
    case Type::Undefined: return "u";
    case Type::Null: return "n";
    case Type::Boolean: return v.asBoolean() ? "t" : "f";
    case Type::Number: {
        double d = v.asNumber();
        if (d == 0)
            d = 0; // -0 and +0 are the same key
        if (std::isnan(d))
            return "N";
        std::snprintf(buffer, sizeof buffer, "d%.17g", d);
        return buffer;
    }
    case Type::String: return "s" + v.asString();
    case Type::Symbol: return "y" + v.asString();
    case Type::Object:
        std::snprintf(buffer, sizeof buffer, "o%p", static_cast<void*>(v.asObject()));
        return buffer;
    }
    return "?";
}

Collection* thisCollection(Realm& realm, const Value& thisValue, Class cls, const char* method)
{
    if (!thisValue.isObject() || thisValue.asObject()->cls != cls)
        realm.throwError(ErrorType::TypeError, std::string(method) + " called on the wrong kind of object");
    return static_cast<Collection*>(thisValue.asObject());
}

void collectionSet(Collection* c, const Value& key, const Value& value)
{
    std::string f = fingerprint(key);
    if (auto it = c->index.find(f); it != c->index.end()) {
        c->entries[it->second].second = value;
        return;
    }
    c->index[f] = c->entries.size();
    c->entries.push_back({ key.isNumber() && key.asNumber() == 0 ? Value::number(0) : key, value });
    c->removed.push_back(false);
    ++c->live;
}

bool collectionDelete(Collection* c, const Value& key)
{
    auto it = c->index.find(fingerprint(key));
    if (it == c->index.end())
        return false;
    c->removed[it->second] = true;
    c->entries[it->second] = {};
    c->index.erase(it);
    --c->live;
    return true;
}

Value propertyDescriptor(Realm& realm, Object* o, const std::string& key)
{
    if ((o->cls == Class::Array || o->cls == Class::Arguments) && (key == "length" || arrayIndex(key))) {
        if (key != "length" && !(arrayIndex(key) && *arrayIndex(key) < o->elements.size()))
            return Value::undefined();
        Object* d = realm.newObject();
        realm.defineValue(d, "value", realm.getProperty(o, key, Value::object(o)), true);
        realm.defineValue(d, "writable", Value::boolean(!o->frozen), true);
        realm.defineValue(d, "enumerable", Value::boolean(key != "length"), true);
        realm.defineValue(d, "configurable", Value::boolean(key != "length" && !o->frozen), true);
        return Value::object(d);
    }
    const Property* p = o->properties.find(key);
    if (!p)
        return Value::undefined();
    Object* d = realm.newObject();
    if (p->accessor) {
        realm.defineValue(d, "get", p->getter ? Value::object(p->getter) : Value::undefined(), true);
        realm.defineValue(d, "set", p->setter ? Value::object(p->setter) : Value::undefined(), true);
    } else {
        realm.defineValue(d, "value", p->value, true);
        realm.defineValue(d, "writable", Value::boolean(p->writable), true);
    }
    realm.defineValue(d, "enumerable", Value::boolean(p->enumerable), true);
    realm.defineValue(d, "configurable", Value::boolean(p->configurable), true);
    return Value::object(d);
}

void defineFromDescriptor(Realm& realm, Object* o, const std::string& key, const Value& descriptor)
{
    if (!descriptor.isObject())
        realm.throwError(ErrorType::TypeError, "Property description must be an object");
    Object* d = descriptor.asObject();
    auto has = [&](const char* name) { return realm.hasProperty(d, name); };
    if ((o->cls == Class::Array || o->cls == Class::Arguments) && (key == "length" || arrayIndex(key))) {
        if (has("value"))
            realm.setProperty(o, key, realm.get(descriptor, "value"), Value::object(o));
        return;
    }
    Property* existing = o->properties.find(key);
    Property p = existing ? *existing : Property { Value::undefined(), nullptr, nullptr, false, false, false, false };
    if (has("get") || has("set")) {
        p.accessor = true;
        p.value = Value::undefined();
        if (has("get")) {
            Value g = realm.get(descriptor, "get");
            p.getter = realm.isCallable(g) ? g.asObject() : nullptr;
        }
        if (has("set")) {
            Value s = realm.get(descriptor, "set");
            p.setter = realm.isCallable(s) ? s.asObject() : nullptr;
        }
    } else if (has("value") || has("writable")) {
        p.accessor = false;
        p.getter = p.setter = nullptr;
        if (has("value"))
            p.value = realm.get(descriptor, "value");
        if (has("writable"))
            p.writable = realm.toBoolean(realm.get(descriptor, "writable"));
    }
    if (has("enumerable"))
        p.enumerable = realm.toBoolean(realm.get(descriptor, "enumerable"));
    if (has("configurable"))
        p.configurable = realm.toBoolean(realm.get(descriptor, "configurable"));
    if (!existing && !o->extensible)
        return;
    o->properties.set(key, p);
}

std::string percentEncode(const std::string& s, const char* keep)
{
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || std::strchr(keep, static_cast<char>(c))) {
            out += static_cast<char>(c);
        } else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}

std::string percentDecode(Realm& realm, const std::string& s, const char* reserved)
{
    std::string out;
    auto hex = [](char c) { return c >= '0' && c <= '9' ? c - '0' : (c | 0x20) >= 'a' && (c | 0x20) <= 'f' ? (c | 0x20) - 'a' + 10 : -1; };
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%') {
            if (i + 2 >= s.size() || hex(s[i + 1]) < 0 || hex(s[i + 2]) < 0)
                realm.throwError(ErrorType::URIError, "URI malformed");
            char c = static_cast<char>(hex(s[i + 1]) * 16 + hex(s[i + 2]));
            if (std::strchr(reserved, c) && c != '\0') {
                out += s.substr(i, 3);
            } else {
                out += c;
            }
            i += 2;
        } else {
            out += s[i];
        }
    }
    return out;
}

} // namespace

namespace builtins {

void installObjects(Realm& realm)
{
    Object* global = realm.global;

    // --- Object ---
    Function* objectCtor = defineConstructor(realm, "Object", 1, realm.objectPrototype, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        Value v = arg(args, 0);
        return v.isNullish() ? Value::object(r.newObject()) : Value::object(r.toObject(v));
    });
    realm.method(objectCtor, "keys", 1, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        std::vector<Value> out;
        for (const std::string& k : r.ownKeys(r.toObject(arg(args, 0))))
            out.push_back(Value::string(k));
        return Value::object(r.newArray(std::move(out)));
    });
    realm.method(objectCtor, "values", 1, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        Object* o = r.toObject(arg(args, 0));
        std::vector<Value> out;
        for (const std::string& k : r.ownKeys(o))
            out.push_back(r.getProperty(o, k, Value::object(o)));
        return Value::object(r.newArray(std::move(out)));
    });
    realm.method(objectCtor, "entries", 1, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        Object* o = r.toObject(arg(args, 0));
        std::vector<Value> out;
        for (const std::string& k : r.ownKeys(o))
            out.push_back(Value::object(r.newArray({ Value::string(k), r.getProperty(o, k, Value::object(o)) })));
        return Value::object(r.newArray(std::move(out)));
    });
    realm.method(objectCtor, "fromEntries", 1, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        Object* o = r.newObject();
        r.iterate(arg(args, 0), [&](const Value& entry) {
            r.defineValue(o, r.toPropertyKey(r.get(entry, "0")), r.get(entry, "1"), true);
            return true;
        });
        return Value::object(o);
    });
    realm.method(objectCtor, "assign", 2, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        Value target = Value::object(r.toObject(arg(args, 0)));
        for (size_t i = 1; i < args.size(); ++i) {
            if (!args[i].isObject())
                continue;
            for (const std::string& k : r.ownKeys(args[i].asObject(), false, true))
                r.set(target, k, r.get(args[i], k));
        }
        return target;
    });
    realm.method(objectCtor, "create", 2, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        Value proto = arg(args, 0);
        if (!proto.isObject() && !proto.isNull())
            r.throwError(ErrorType::TypeError, "Object prototype may only be an Object or null");
        Object* o = r.make<Object>(Class::Object, proto.isObject() ? proto.asObject() : nullptr);
        if (arg(args, 1).isObject()) {
            Object* props = arg(args, 1).asObject();
            for (const std::string& k : r.ownKeys(props))
                defineFromDescriptor(r, o, k, r.get(arg(args, 1), k));
        }
        return Value::object(o);
    });
    realm.method(objectCtor, "getPrototypeOf", 1, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        Object* o = r.toObject(arg(args, 0));
        return Value::object(o->proto);
    });
    realm.method(objectCtor, "setPrototypeOf", 2, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        if (arg(args, 0).isObject())
            arg(args, 0).asObject()->proto = arg(args, 1).isObject() ? arg(args, 1).asObject() : nullptr;
        (void)r;
        return arg(args, 0);
    });
    realm.method(objectCtor, "defineProperty", 3, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        if (!arg(args, 0).isObject())
            r.throwError(ErrorType::TypeError, "Object.defineProperty called on non-object");
        defineFromDescriptor(r, arg(args, 0).asObject(), r.toPropertyKey(arg(args, 1)), arg(args, 2));
        return arg(args, 0);
    });
    realm.method(objectCtor, "defineProperties", 2, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        if (!arg(args, 0).isObject() || !arg(args, 1).isObject())
            r.throwError(ErrorType::TypeError, "Object.defineProperties called on non-object");
        for (const std::string& k : r.ownKeys(arg(args, 1).asObject(), false, true))
            defineFromDescriptor(r, arg(args, 0).asObject(), k, r.get(arg(args, 1), k));
        return arg(args, 0);
    });
    realm.method(objectCtor, "getOwnPropertyNames", 1, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        std::vector<Value> out;
        for (const std::string& k : r.ownKeys(r.toObject(arg(args, 0)), true))
            out.push_back(Value::string(k));
        return Value::object(r.newArray(std::move(out)));
    });
    realm.method(objectCtor, "getOwnPropertySymbols", 1, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        std::vector<Value> out;
        for (const std::string& k : r.ownKeys(r.toObject(arg(args, 0)), true, true)) {
            if (isSymbolKey(k))
                out.push_back(Value::symbol(std::make_shared<const JsString>(k)));
        }
        return Value::object(r.newArray(std::move(out)));
    });
    realm.method(objectCtor, "getOwnPropertyDescriptor", 2, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        return propertyDescriptor(r, r.toObject(arg(args, 0)), r.toPropertyKey(arg(args, 1)));
    });
    realm.method(objectCtor, "getOwnPropertyDescriptors", 1, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        Object* o = r.toObject(arg(args, 0));
        Object* out = r.newObject();
        for (const std::string& k : r.ownKeys(o, true, true))
            r.defineValue(out, k, propertyDescriptor(r, o, k), true);
        return Value::object(out);
    });
    auto freeze = [](Realm&, const Value&, std::span<const Value> args, Object*) {
        if (arg(args, 0).isObject()) {
            Object* o = arg(args, 0).asObject();
            o->extensible = false;
            o->frozen = true;
            for (const std::string& k : o->properties.keys()) {
                Property* p = o->properties.find(k);
                p->configurable = false;
                if (!p->accessor)
                    p->writable = false;
            }
        }
        return arg(args, 0);
    };
    realm.method(objectCtor, "freeze", 1, freeze);
    realm.method(objectCtor, "seal", 1, [](Realm&, const Value&, std::span<const Value> args, Object*) {
        if (arg(args, 0).isObject())
            arg(args, 0).asObject()->extensible = false;
        return arg(args, 0);
    });
    realm.method(objectCtor, "preventExtensions", 1, [](Realm&, const Value&, std::span<const Value> args, Object*) {
        if (arg(args, 0).isObject())
            arg(args, 0).asObject()->extensible = false;
        return arg(args, 0);
    });
    realm.method(objectCtor, "isFrozen", 1, [](Realm&, const Value&, std::span<const Value> args, Object*) {
        return Value::boolean(!arg(args, 0).isObject() || arg(args, 0).asObject()->frozen);
    });
    realm.method(objectCtor, "isSealed", 1, [](Realm&, const Value&, std::span<const Value> args, Object*) {
        return Value::boolean(!arg(args, 0).isObject() || !arg(args, 0).asObject()->extensible);
    });
    realm.method(objectCtor, "isExtensible", 1, [](Realm&, const Value&, std::span<const Value> args, Object*) {
        return Value::boolean(arg(args, 0).isObject() && arg(args, 0).asObject()->extensible);
    });
    realm.method(objectCtor, "is", 2, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        Value a = arg(args, 0), b = arg(args, 1);
        if (a.isNumber() && b.isNumber()) {
            double x = a.asNumber(), y = b.asNumber();
            if (std::isnan(x) && std::isnan(y))
                return Value::boolean(true);
            if (x == 0 && y == 0)
                return Value::boolean(std::signbit(x) == std::signbit(y));
        }
        return Value::boolean(r.strictEquals(a, b));
    });
    realm.method(objectCtor, "hasOwn", 2, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        Object* o = r.toObject(arg(args, 0));
        std::string key = r.toPropertyKey(arg(args, 1));
        return Value::boolean(!propertyDescriptor(r, o, key).isUndefined() || (o->cls == Class::Host && r.hasProperty(o, key)));
    });

    Object* op = realm.objectPrototype;
    realm.method(op, "hasOwnProperty", 1, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        Object* o = r.toObject(self);
        std::string key = r.toPropertyKey(arg(args, 0));
        if (o->cls == Class::String && o->internal.isString())
            return Value::boolean(key == "length" || (arrayIndex(key) && *arrayIndex(key) < o->internal.jsString().length()) || o->properties.find(key));
        return Value::boolean(!propertyDescriptor(r, o, key).isUndefined());
    });
    realm.method(op, "isPrototypeOf", 1, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        if (!arg(args, 0).isObject())
            return Value::boolean(false);
        Object* me = r.toObject(self);
        for (Object* o = arg(args, 0).asObject()->proto; o; o = o->proto) {
            if (o == me)
                return Value::boolean(true);
        }
        return Value::boolean(false);
    });
    realm.method(op, "propertyIsEnumerable", 1, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        Object* o = r.toObject(self);
        std::string key = r.toPropertyKey(arg(args, 0));
        if (o->cls == Class::Array && arrayIndex(key))
            return Value::boolean(*arrayIndex(key) < o->elements.size());
        const Property* p = o->properties.find(key);
        return Value::boolean(p && p->enumerable);
    });
    realm.method(op, "toString", 0, [](Realm& r, const Value& self, std::span<const Value>, Object*) {
        if (self.isUndefined())
            return Value::string("[object Undefined]");
        if (self.isNull())
            return Value::string("[object Null]");
        Object* o = r.toObject(self);
        Value tag = r.getProperty(o, r.symbolToStringTag, self);
        if (tag.isString())
            return Value::string("[object " + tag.asString() + "]");
        static const char* names[] = { "Object", "Array", "Function", "Error", "Boolean", "Number", "String", "Symbol", "Date", "RegExp",
                                       "Map", "Set", "Arguments", "Object", "Object", "Promise", "Object" };
        return Value::string(std::string("[object ") + names[static_cast<size_t>(o->cls)] + "]");
    });
    realm.method(op, "toLocaleString", 0, [](Realm& r, const Value& self, std::span<const Value>, Object*) {
        return r.call(r.get(self, "toString"), self);
    });
    realm.method(op, "valueOf", 0, [](Realm& r, const Value& self, std::span<const Value>, Object*) { return Value::object(r.toObject(self)); });
    realm.defineAccessor(op, "__proto__",
        [](Realm& r, const Value& self, std::span<const Value>, Object*) { return Value::object(r.toObject(self)->proto); },
        [](Realm&, const Value& self, std::span<const Value> args, Object*) {
            if (self.isObject() && (arg(args, 0).isObject() || arg(args, 0).isNull()))
                self.asObject()->proto = arg(args, 0).isObject() ? arg(args, 0).asObject() : nullptr;
            return Value::undefined();
        });

    // --- Function ---
    Function* functionCtor = defineConstructor(realm, "Function", 1, realm.functionPrototype, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        std::string params, body;
        for (size_t i = 0; i + 1 < args.size(); ++i)
            params += (i ? "," : "") + r.toString(args[i]);
        if (!args.empty())
            body = r.toString(args.back());
        auto result = r.evaluate("(function anonymous(" + params + "\n) {\n" + body + "\n})", "Function");
        if (!result)
            r.throwError(ErrorType::SyntaxError, result.error());
        return *result;
    });
    (void)functionCtor;
    Object* fp = realm.functionPrototype;
    realm.method(fp, "call", 1, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        return r.call(self, arg(args, 0), args.size() > 1 ? args.subspan(1) : std::span<const Value> {});
    });
    realm.method(fp, "apply", 2, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        std::vector<Value> list = arg(args, 1).isNullish() ? std::vector<Value> {} : elementsOf(r, arg(args, 1));
        return r.call(self, arg(args, 0), list);
    });
    realm.method(fp, "bind", 1, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        if (!r.isCallable(self))
            r.throwError(ErrorType::TypeError, "Bind must be called on a function");
        Function* f = r.make<Function>(r.functionPrototype);
        f->boundTarget = self.asObject();
        f->boundThis = arg(args, 0);
        if (args.size() > 1)
            f->boundArgs.assign(args.begin() + 1, args.end());
        auto* target = dynamic_cast<Function*>(self.asObject());
        f->constructor = target && (target->constructor || target->boundTarget);
        r.defineValue(f, "name", Value::string("bound " + r.toString(r.get(self, "name"))));
        double length = std::max(0.0, r.toNumber(r.get(self, "length")) - static_cast<double>(f->boundArgs.size()));
        r.defineValue(f, "length", Value::number(length));
        return Value::object(f);
    });
    realm.method(fp, "toString", 0, [](Realm& r, const Value& self, std::span<const Value>, Object*) {
        return Value::string("function " + r.toString(r.get(self, "name")) + "() { [native code] }");
    });
    realm.method(fp, realm.symbolHasInstance, 1, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        Value proto = r.get(self, "prototype");
        if (!arg(args, 0).isObject() || !proto.isObject())
            return Value::boolean(false);
        for (Object* o = arg(args, 0).asObject()->proto; o; o = o->proto) {
            if (o == proto.asObject())
                return Value::boolean(true);
        }
        return Value::boolean(false);
    });

    // --- Symbol ---
    Function* symbolCtor = realm.newFunction("Symbol", 0, [](Realm& r, const Value&, std::span<const Value> args, Object* newTarget) {
        if (newTarget)
            r.throwError(ErrorType::TypeError, "Symbol is not a constructor");
        return r.newSymbol(arg(args, 0).isUndefined() ? "" : r.toString(arg(args, 0)));
    });
    realm.defineValue(global, "Symbol", Value::object(symbolCtor));
    realm.defineValue(symbolCtor, "prototype", Value::object(realm.symbolPrototype));
    realm.defineValue(realm.symbolPrototype, "constructor", Value::object(symbolCtor));
    auto wellKnown = [&](const char* name, const std::string& key) {
        realm.defineValue(symbolCtor, name, Value::symbol(std::make_shared<const JsString>(key)));
    };
    wellKnown("iterator", realm.symbolIterator);
    wellKnown("asyncIterator", realm.symbolAsyncIterator);
    wellKnown("hasInstance", realm.symbolHasInstance);
    wellKnown("toStringTag", realm.symbolToStringTag);
    wellKnown("toPrimitive", realm.symbolToPrimitive);
    auto registry = std::make_shared<std::unordered_map<std::string, Value>>();
    realm.method(symbolCtor, "for", 1, [registry](Realm& r, const Value&, std::span<const Value> args, Object*) {
        std::string key = r.toString(arg(args, 0));
        auto it = registry->find(key);
        if (it == registry->end())
            it = registry->emplace(key, r.newSymbol(key)).first;
        return it->second;
    });
    realm.method(realm.symbolPrototype, "toString", 0, [](Realm& r, const Value& self, std::span<const Value>, Object*) {
        Value s = self.isObject() ? self.asObject()->internal : self;
        if (!s.isSymbol())
            r.throwError(ErrorType::TypeError, "not a symbol");
        return Value::string("Symbol(" + s.asString().substr(s.asString().find(':', 1) + 1) + ")");
    });
    realm.method(realm.symbolPrototype, "valueOf", 0, [](Realm&, const Value& self, std::span<const Value>, Object*) {
        return self.isObject() ? self.asObject()->internal : self;
    });

    // --- Array ---
    Function* arrayCtor = defineConstructor(realm, "Array", 1, realm.arrayPrototype, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        if (args.size() == 1 && args[0].isNumber()) {
            double n = args[0].asNumber();
            if (n < 0 || n != std::floor(n) || n > 4294967295.0)
                r.throwError(ErrorType::RangeError, "Invalid array length");
            return Value::object(r.newArray(std::vector<Value>(static_cast<size_t>(n))));
        }
        return Value::object(r.newArray(std::vector<Value>(args.begin(), args.end())));
    });
    realm.method(arrayCtor, "isArray", 1, [](Realm&, const Value&, std::span<const Value> args, Object*) {
        return Value::boolean(arg(args, 0).isObject() && arg(args, 0).asObject()->cls == Class::Array);
    });
    realm.method(arrayCtor, "of", 0, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        return Value::object(r.newArray(std::vector<Value>(args.begin(), args.end())));
    });
    realm.method(arrayCtor, "from", 1, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        Value source = arg(args, 0), mapFn = arg(args, 1);
        std::vector<Value> items;
        if (source.isNullish())
            r.throwError(ErrorType::TypeError, r.describe(source) + " is not iterable");
        bool iterable = source.isString() || (source.isObject() && r.isCallable(r.get(source, r.symbolIterator)));
        if (iterable) {
            r.iterate(source, [&](const Value& v) {
                items.push_back(v);
                return true;
            });
        } else {
            items = elementsOf(r, source);
        }
        if (r.isCallable(mapFn)) {
            for (size_t i = 0; i < items.size(); ++i) {
                Value cargs[] = { items[i], Value::number(static_cast<double>(i)) };
                items[i] = r.call(mapFn, arg(args, 2), cargs);
            }
        }
        return Value::object(r.newArray(std::move(items)));
    });

    Object* ap = realm.arrayPrototype;
    realm.method(ap, "push", 1, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        Object* a = thisArray(r, self, "push");
        if (a->frozen)
            r.throwError(ErrorType::TypeError, "Cannot add property, object is not extensible");
        a->elements.insert(a->elements.end(), args.begin(), args.end());
        return Value::number(static_cast<double>(a->elements.size()));
    });
    realm.method(ap, "pop", 0, [](Realm& r, const Value& self, std::span<const Value>, Object*) {
        Object* a = thisArray(r, self, "pop");
        if (a->elements.empty())
            return Value::undefined();
        Value v = a->elements.back();
        a->elements.pop_back();
        return v;
    });
    realm.method(ap, "shift", 0, [](Realm& r, const Value& self, std::span<const Value>, Object*) {
        Object* a = thisArray(r, self, "shift");
        if (a->elements.empty())
            return Value::undefined();
        Value v = a->elements.front();
        a->elements.erase(a->elements.begin());
        return v;
    });
    realm.method(ap, "unshift", 1, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        Object* a = thisArray(r, self, "unshift");
        a->elements.insert(a->elements.begin(), args.begin(), args.end());
        return Value::number(static_cast<double>(a->elements.size()));
    });
    realm.method(ap, "slice", 2, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        std::vector<Value> items = elementsOf(r, self);
        size_t start = relativeIndex(r, arg(args, 0), items.size(), 0), end = relativeIndex(r, arg(args, 1), items.size(), items.size());
        std::vector<Value> out;
        if (start < end)
            out.assign(items.begin() + static_cast<std::ptrdiff_t>(start), items.begin() + static_cast<std::ptrdiff_t>(end));
        return Value::object(r.newArray(std::move(out)));
    });
    realm.method(ap, "splice", 2, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        Object* a = thisArray(r, self, "splice");
        size_t len = a->elements.size();
        size_t start = relativeIndex(r, arg(args, 0), len, 0);
        size_t count = args.size() < 2 ? len - start : static_cast<size_t>(std::clamp(r.toIntegerOrInfinity(args[1]), 0.0, static_cast<double>(len - start)));
        if (args.empty())
            count = 0;
        auto first = a->elements.begin() + static_cast<std::ptrdiff_t>(start);
        std::vector<Value> removed(first, first + static_cast<std::ptrdiff_t>(count));
        a->elements.erase(first, first + static_cast<std::ptrdiff_t>(count));
        if (args.size() > 2)
            a->elements.insert(a->elements.begin() + static_cast<std::ptrdiff_t>(start), args.begin() + 2, args.end());
        return Value::object(r.newArray(std::move(removed)));
    });
    realm.method(ap, "concat", 1, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        std::vector<Value> out = elementsOf(r, self);
        for (const Value& v : args) {
            if (v.isObject() && v.asObject()->cls == Class::Array)
                out.insert(out.end(), v.asObject()->elements.begin(), v.asObject()->elements.end());
            else
                out.push_back(v);
        }
        return Value::object(r.newArray(std::move(out)));
    });
    realm.method(ap, "join", 1, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        std::string separator = arg(args, 0).isUndefined() ? "," : r.toString(arg(args, 0));
        std::string out;
        // Cycles (an array containing itself) join as empty.
        static thread_local std::vector<Object*> active;
        if (self.isObject() && std::find(active.begin(), active.end(), self.asObject()) != active.end())
            return Value::string("");
        if (self.isObject())
            active.push_back(self.asObject());
        std::vector<Value> items = elementsOf(r, self);
        try {
            for (size_t i = 0; i < items.size(); ++i) {
                if (i)
                    out += separator;
                if (!items[i].isNullish())
                    out += r.toString(items[i]);
            }
        } catch (...) {
            if (self.isObject())
                active.pop_back();
            throw;
        }
        if (self.isObject())
            active.pop_back();
        return Value::string(std::move(out));
    });
    realm.method(ap, "toString", 0, [](Realm& r, const Value& self, std::span<const Value>, Object*) {
        return r.call(r.get(self, "join"), self);
    });
    realm.method(ap, "reverse", 0, [](Realm& r, const Value& self, std::span<const Value>, Object*) {
        Object* a = thisArray(r, self, "reverse");
        std::reverse(a->elements.begin(), a->elements.end());
        return self;
    });
    auto indexOf = [](bool fromEnd, bool includes) {
        return [fromEnd, includes](Realm& r, const Value& self, std::span<const Value> args, Object*) {
            std::vector<Value> items = elementsOf(r, self);
            Value target = arg(args, 0);
            auto len = static_cast<double>(items.size());
            if (!fromEnd) {
                double from = args.size() > 1 ? r.toIntegerOrInfinity(args[1]) : 0;
                if (from < 0)
                    from = std::max(0.0, len + from);
                for (double i = from; i < len; ++i) {
                    const Value& v = items[static_cast<size_t>(i)];
                    if (includes ? r.sameValueZero(v, target) : r.strictEquals(v, target))
                        return includes ? Value::boolean(true) : Value::number(i);
                }
            } else {
                double from = args.size() > 1 ? r.toIntegerOrInfinity(args[1]) : len - 1;
                if (from < 0)
                    from += len;
                for (double i = std::min(from, len - 1); i >= 0; --i) {
                    if (r.strictEquals(items[static_cast<size_t>(i)], target))
                        return Value::number(i);
                }
            }
            return includes ? Value::boolean(false) : Value::number(-1);
        };
    };
    realm.method(ap, "indexOf", 1, indexOf(false, false));
    realm.method(ap, "lastIndexOf", 1, indexOf(true, false));
    realm.method(ap, "includes", 1, indexOf(false, true));

    // Callback methods: fn(element, index, array).
    auto each = [](Realm& r, const Value& self, std::span<const Value> args, const char* name, const std::function<bool(size_t, const Value&, const Value&)>& step) {
        Value fn = callback(r, args, name);
        Value thisArg = arg(args, 1);
        Object* a = self.isObject() && (self.asObject()->cls == Class::Array || self.asObject()->cls == Class::Arguments) ? self.asObject() : nullptr;
        std::vector<Value> snapshot = a ? std::vector<Value> {} : elementsOf(r, self);
        size_t length = a ? a->elements.size() : snapshot.size();
        for (size_t i = 0; i < length; ++i) {
            if (a && i >= a->elements.size())
                break;
            Value element = a ? a->elements[i] : snapshot[i];
            Value cargs[] = { element, Value::number(static_cast<double>(i)), self };
            if (!step(i, element, r.call(fn, thisArg, cargs)))
                break;
        }
    };
    realm.method(ap, "forEach", 1, [each](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        each(r, self, args, "forEach", [](size_t, const Value&, const Value&) { return true; });
        return Value::undefined();
    });
    realm.method(ap, "map", 1, [each](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        std::vector<Value> out;
        each(r, self, args, "map", [&](size_t, const Value&, const Value& result) {
            out.push_back(result);
            return true;
        });
        return Value::object(r.newArray(std::move(out)));
    });
    realm.method(ap, "filter", 1, [each](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        std::vector<Value> out;
        each(r, self, args, "filter", [&](size_t, const Value& element, const Value& result) {
            if (r.toBoolean(result))
                out.push_back(element);
            return true;
        });
        return Value::object(r.newArray(std::move(out)));
    });
    realm.method(ap, "some", 1, [each](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        bool found = false;
        each(r, self, args, "some", [&](size_t, const Value&, const Value& result) {
            found = r.toBoolean(result);
            return !found;
        });
        return Value::boolean(found);
    });
    realm.method(ap, "every", 1, [each](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        bool all = true;
        each(r, self, args, "every", [&](size_t, const Value&, const Value& result) {
            all = r.toBoolean(result);
            return all;
        });
        return Value::boolean(all);
    });
    auto finder = [each](bool wantIndex, bool fromEnd) {
        return [each, wantIndex, fromEnd](Realm& r, const Value& self, std::span<const Value> args, Object*) {
            if (fromEnd) {
                Value fn = callback(r, args, "findLast");
                std::vector<Value> items = elementsOf(r, self);
                for (size_t i = items.size(); i-- > 0;) {
                    Value cargs[] = { items[i], Value::number(static_cast<double>(i)), self };
                    if (r.toBoolean(r.call(fn, arg(args, 1), cargs)))
                        return wantIndex ? Value::number(static_cast<double>(i)) : items[i];
                }
                return wantIndex ? Value::number(-1) : Value::undefined();
            }
            Value found = wantIndex ? Value::number(-1) : Value::undefined();
            each(r, self, args, "find", [&](size_t i, const Value& element, const Value& result) {
                if (!r.toBoolean(result))
                    return true;
                found = wantIndex ? Value::number(static_cast<double>(i)) : element;
                return false;
            });
            return found;
        };
    };
    realm.method(ap, "find", 1, finder(false, false));
    realm.method(ap, "findIndex", 1, finder(true, false));
    realm.method(ap, "findLast", 1, finder(false, true));
    realm.method(ap, "findLastIndex", 1, finder(true, true));
    auto reducer = [](bool right) {
        return [right](Realm& r, const Value& self, std::span<const Value> args, Object*) {
            Value fn = callback(r, args, "reduce");
            std::vector<Value> items = elementsOf(r, self);
            if (right)
                std::reverse(items.begin(), items.end());
            size_t i = 0;
            Value acc;
            if (args.size() > 1) {
                acc = args[1];
            } else {
                if (items.empty())
                    r.throwError(ErrorType::TypeError, "Reduce of empty array with no initial value");
                acc = items[i++];
            }
            for (; i < items.size(); ++i) {
                double index = right ? static_cast<double>(items.size() - 1 - i) : static_cast<double>(i);
                Value cargs[] = { acc, items[i], Value::number(index), self };
                acc = r.call(fn, Value::undefined(), cargs);
            }
            return acc;
        };
    };
    realm.method(ap, "reduce", 1, reducer(false));
    realm.method(ap, "reduceRight", 1, reducer(true));
    realm.method(ap, "sort", 1, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        Object* a = thisArray(r, self, "sort");
        Value compare = arg(args, 0);
        std::vector<Value> items = a->elements;
        auto undefinedEnd = std::stable_partition(items.begin(), items.end(), [](const Value& v) { return !v.isUndefined(); });
        if (r.isCallable(compare)) {
            std::stable_sort(items.begin(), undefinedEnd, [&](const Value& x, const Value& y) {
                Value cargs[] = { x, y };
                double c = r.toNumber(r.call(compare, Value::undefined(), cargs));
                return c < 0;
            });
        } else {
            std::vector<std::pair<std::u16string, Value>> keyed;
            for (auto it = items.begin(); it != undefinedEnd; ++it)
                keyed.push_back({ toUtf16(r.toString(*it)), *it });
            std::stable_sort(keyed.begin(), keyed.end(), [](const auto& x, const auto& y) { return x.first < y.first; });
            for (size_t i = 0; i < keyed.size(); ++i)
                items[i] = keyed[i].second;
        }
        a->elements = std::move(items);
        return self;
    });
    realm.method(ap, "fill", 1, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        Object* a = thisArray(r, self, "fill");
        size_t start = relativeIndex(r, arg(args, 1), a->elements.size(), 0), end = relativeIndex(r, arg(args, 2), a->elements.size(), a->elements.size());
        for (size_t i = start; i < end; ++i)
            a->elements[i] = arg(args, 0);
        return self;
    });
    realm.method(ap, "at", 1, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        std::vector<Value> items = elementsOf(r, self);
        double i = r.toIntegerOrInfinity(arg(args, 0));
        if (i < 0)
            i += static_cast<double>(items.size());
        return i >= 0 && i < static_cast<double>(items.size()) ? items[static_cast<size_t>(i)] : Value::undefined();
    });
    realm.method(ap, "flat", 0, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        std::vector<Value> out;
        flattenInto(elementsOf(r, self), arg(args, 0).isUndefined() ? 1 : r.toIntegerOrInfinity(arg(args, 0)), out);
        return Value::object(r.newArray(std::move(out)));
    });
    realm.method(ap, "flatMap", 1, [each](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        std::vector<Value> out;
        each(r, self, args, "flatMap", [&](size_t, const Value&, const Value& result) {
            if (result.isObject() && result.asObject()->cls == Class::Array)
                out.insert(out.end(), result.asObject()->elements.begin(), result.asObject()->elements.end());
            else
                out.push_back(result);
            return true;
        });
        return Value::object(r.newArray(std::move(out)));
    });
    realm.method(ap, "keys", 0, [](Realm& r, const Value& self, std::span<const Value>, Object*) { return r.makeIterator(self, Iterator::Kind::Keys); });
    realm.method(ap, "entries", 0, [](Realm& r, const Value& self, std::span<const Value>, Object*) { return r.makeIterator(self, Iterator::Kind::Entries); });
    Function* values = realm.method(ap, "values", 0, [](Realm& r, const Value& self, std::span<const Value>, Object*) { return r.makeIterator(self, Iterator::Kind::Values); });
    realm.defineValue(ap, realm.symbolIterator, Value::object(values));

    // --- Iterators ---
    realm.method(realm.iteratorPrototype, realm.symbolIterator, 0, [](Realm&, const Value& self, std::span<const Value>, Object*) { return self; });
    realm.method(realm.arrayIteratorPrototype, "next", 0, [](Realm& r, const Value& self, std::span<const Value>, Object*) {
        auto* it = self.isObject() ? dynamic_cast<Iterator*>(self.asObject()) : nullptr;
        if (!it)
            r.throwError(ErrorType::TypeError, "next called on a non-iterator");
        if (it->done)
            return builtins::iteratorResult(r, Value::undefined(), true);
        const Value& t = it->target;
        auto pair = [&](Value k, Value v) { return Value::object(r.newArray({ std::move(k), std::move(v) })); };
        if (t.isString()) {
            const std::string& s = t.asString();
            if (it->position >= s.size()) {
                it->done = true;
                return builtins::iteratorResult(r, Value::undefined(), true);
            }
            auto c = static_cast<unsigned char>(s[it->position]);
            size_t n = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
            Value ch = Value::string(s.substr(it->position, n));
            it->position += n;
            return builtins::iteratorResult(r, ch, false);
        }
        if (t.isObject() && (t.asObject()->cls == Class::Map || t.asObject()->cls == Class::Set)) {
            auto* c = static_cast<Collection*>(t.asObject());
            while (it->position < c->entries.size() && c->removed[it->position])
                ++it->position;
            if (it->position >= c->entries.size()) {
                it->done = true;
                return builtins::iteratorResult(r, Value::undefined(), true);
            }
            const auto& [k, v] = c->entries[it->position++];
            bool isMap = t.asObject()->cls == Class::Map;
            if (it->kind == Iterator::Kind::Entries)
                return builtins::iteratorResult(r, pair(k, isMap ? v : k), false);
            return builtins::iteratorResult(r, it->kind == Iterator::Kind::Keys || !isMap ? k : v, false);
        }
        // Arrays and array-likes.
        size_t length = t.isObject() && (t.asObject()->cls == Class::Array || t.asObject()->cls == Class::Arguments)
            ? t.asObject()->elements.size()
            : static_cast<size_t>(std::max(0.0, r.toIntegerOrInfinity(r.get(t, "length"))));
        if (it->position >= length) {
            it->done = true;
            return builtins::iteratorResult(r, Value::undefined(), true);
        }
        size_t i = it->position++;
        Value index = Value::number(static_cast<double>(i));
        if (it->kind == Iterator::Kind::Keys)
            return builtins::iteratorResult(r, index, false);
        Value v = r.get(t, std::to_string(i));
        return builtins::iteratorResult(r, it->kind == Iterator::Kind::Entries ? pair(index, v) : v, false);
    });
    realm.defineValue(realm.arrayIteratorPrototype, realm.symbolToStringTag, Value::string("Array Iterator"));

    // --- Errors ---
    static const char* errorNames[] = { "Error", "TypeError", "RangeError", "SyntaxError", "ReferenceError", "EvalError", "URIError" };
    for (size_t i = 0; i < 7; ++i) {
        Object* proto = i == 0 ? realm.errorPrototype : realm.make<Object>(Class::Object, realm.errorPrototype);
        realm.errorPrototypes[i] = proto;
        Function* ctor = defineConstructor(realm, errorNames[i], 1, proto, [i](Realm& r, const Value&, std::span<const Value> args, Object* newTarget) {
            Object* errorProto = r.errorPrototypes[i];
            if (newTarget) {
                Value p = r.get(Value::object(newTarget), "prototype");
                if (p.isObject())
                    errorProto = p.asObject();
            }
            Object* e = r.make<Object>(Class::Error, errorProto);
            if (!arg(args, 0).isUndefined())
                r.defineValue(e, "message", Value::string(r.toString(arg(args, 0))));
            if (arg(args, 1).isObject() && r.hasProperty(arg(args, 1).asObject(), "cause"))
                r.defineValue(e, "cause", r.get(arg(args, 1), "cause"));
            std::string name = r.toString(r.get(Value::object(e), "name"));
            std::string message = r.toString(r.get(Value::object(e), "message"));
            r.defineValue(e, "stack", Value::string(name + (message.empty() ? "" : ": " + message) + "\n    at " + r.currentScript + ":" + std::to_string(r.currentLine)));
            return Value::object(e);
        });
        realm.errorConstructors[i] = ctor;
        realm.defineValue(proto, "name", Value::string(errorNames[i]));
        realm.defineValue(proto, "message", Value::string(""));
        if (i > 0)
            ctor->proto = realm.errorConstructors[0];
    }
    realm.method(realm.errorPrototype, "toString", 0, [](Realm& r, const Value& self, std::span<const Value>, Object*) {
        std::string name = r.toString(r.get(self, "name")), message = r.toString(r.get(self, "message"));
        if (message.empty())
            return Value::string(name);
        return Value::string(name.empty() ? message : name + ": " + message);
    });
    realm.method(realm.errorConstructors[0], "captureStackTrace", 1, [](Realm&, const Value&, std::span<const Value>, Object*) { return Value::undefined(); });

    // --- Map, Set, WeakMap, WeakSet ---
    auto collectionCtor = [](Class cls, bool isMap) {
        return [cls, isMap](Realm& r, const Value&, std::span<const Value> args, Object* newTarget) {
            if (!newTarget)
                r.throwError(ErrorType::TypeError, "Constructor requires 'new'");
            Value p = r.get(Value::object(newTarget), "prototype");
            auto* c = r.make<Collection>(cls, p.isObject() ? p.asObject() : (isMap ? r.mapPrototype : r.setPrototype));
            if (!arg(args, 0).isNullish()) {
                r.iterate(arg(args, 0), [&](const Value& v) {
                    if (isMap)
                        collectionSet(c, r.get(v, "0"), r.get(v, "1"));
                    else
                        collectionSet(c, v, v);
                    return true;
                });
            }
            return Value::object(c);
        };
    };
    for (bool isMap : { true, false }) {
        Object* proto = isMap ? realm.mapPrototype : realm.setPrototype;
        Class cls = isMap ? Class::Map : Class::Set;
        defineConstructor(realm, isMap ? "Map" : "Set", 0, proto, collectionCtor(cls, isMap));
        realm.method(proto, isMap ? "set" : "add", isMap ? 2 : 1, [cls, isMap](Realm& r, const Value& self, std::span<const Value> args, Object*) {
            collectionSet(thisCollection(r, self, cls, isMap ? "Map.prototype.set" : "Set.prototype.add"), arg(args, 0), isMap ? arg(args, 1) : arg(args, 0));
            return self;
        });
        if (isMap) {
            realm.method(proto, "get", 1, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
                Collection* c = thisCollection(r, self, Class::Map, "Map.prototype.get");
                auto it = c->index.find(fingerprint(arg(args, 0)));
                return it == c->index.end() ? Value::undefined() : c->entries[it->second].second;
            });
        }
        realm.method(proto, "has", 1, [cls](Realm& r, const Value& self, std::span<const Value> args, Object*) {
            Collection* c = thisCollection(r, self, cls, "has");
            return Value::boolean(c->index.contains(fingerprint(arg(args, 0))));
        });
        realm.method(proto, "delete", 1, [cls](Realm& r, const Value& self, std::span<const Value> args, Object*) {
            return Value::boolean(collectionDelete(thisCollection(r, self, cls, "delete"), arg(args, 0)));
        });
        realm.method(proto, "clear", 0, [cls](Realm& r, const Value& self, std::span<const Value>, Object*) {
            Collection* c = thisCollection(r, self, cls, "clear");
            std::fill(c->removed.begin(), c->removed.end(), true);
            for (auto& e : c->entries)
                e = {};
            c->index.clear();
            c->live = 0;
            return Value::undefined();
        });
        realm.defineAccessor(proto, "size", [cls](Realm& r, const Value& self, std::span<const Value>, Object*) {
            return Value::number(static_cast<double>(thisCollection(r, self, cls, "size")->live));
        });
        realm.method(proto, "forEach", 1, [cls, isMap](Realm& r, const Value& self, std::span<const Value> args, Object*) {
            Collection* c = thisCollection(r, self, cls, "forEach");
            Value fn = callback(r, args, "forEach");
            for (size_t i = 0; i < c->entries.size(); ++i) {
                if (c->removed[i])
                    continue;
                Value cargs[] = { c->entries[i].second, c->entries[i].first, self };
                if (!isMap)
                    cargs[0] = c->entries[i].first;
                r.call(fn, arg(args, 1), cargs);
            }
            return Value::undefined();
        });
        realm.method(proto, "keys", 0, [](Realm& r, const Value& self, std::span<const Value>, Object*) { return r.makeIterator(self, Iterator::Kind::Keys); });
        Function* valuesFn = realm.method(proto, "values", 0, [](Realm& r, const Value& self, std::span<const Value>, Object*) { return r.makeIterator(self, Iterator::Kind::Values); });
        Function* entriesFn = realm.method(proto, "entries", 0, [](Realm& r, const Value& self, std::span<const Value>, Object*) { return r.makeIterator(self, Iterator::Kind::Entries); });
        realm.defineValue(proto, realm.symbolIterator, Value::object(isMap ? entriesFn : valuesFn));
        realm.defineValue(proto, realm.symbolToStringTag, Value::string(isMap ? "Map" : "Set"));
    }
    // Weak collections hold their keys strongly here (pages are short-lived).
    for (bool isMap : { true, false }) {
        Object* proto = realm.make<Object>(Class::Object, isMap ? realm.mapPrototype : realm.setPrototype);
        defineConstructor(realm, isMap ? "WeakMap" : "WeakSet", 0, proto, collectionCtor(isMap ? Class::Map : Class::Set, isMap));
    }

    // --- Reflect ---
    Object* reflect = realm.newObject();
    realm.defineValue(global, "Reflect", Value::object(reflect));
    realm.method(reflect, "apply", 3, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        return r.call(arg(args, 0), arg(args, 1), elementsOf(r, arg(args, 2)));
    });
    realm.method(reflect, "construct", 2, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        Object* newTarget = arg(args, 2).isObject() ? arg(args, 2).asObject() : nullptr;
        return r.construct(arg(args, 0), elementsOf(r, arg(args, 1)), newTarget);
    });
    realm.method(reflect, "get", 2, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        return r.get(arg(args, 0), r.toPropertyKey(arg(args, 1)));
    });
    realm.method(reflect, "set", 3, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        r.set(arg(args, 0), r.toPropertyKey(arg(args, 1)), arg(args, 2));
        return Value::boolean(true);
    });
    realm.method(reflect, "has", 2, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        if (!arg(args, 0).isObject())
            r.throwError(ErrorType::TypeError, "Reflect.has called on non-object");
        return Value::boolean(r.hasProperty(arg(args, 0).asObject(), r.toPropertyKey(arg(args, 1))));
    });
    realm.method(reflect, "ownKeys", 1, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        std::vector<Value> out;
        for (const std::string& k : r.ownKeys(r.toObject(arg(args, 0)), true, true))
            out.push_back(isSymbolKey(k) ? Value::symbol(std::make_shared<const JsString>(k)) : Value::string(k));
        return Value::object(r.newArray(std::move(out)));
    });
    realm.method(reflect, "deleteProperty", 2, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        return Value::boolean(r.deleteProperty(r.toObject(arg(args, 0)), r.toPropertyKey(arg(args, 1))));
    });
    for (const char* name : { "getPrototypeOf", "setPrototypeOf", "defineProperty", "getOwnPropertyDescriptor" })
        realm.defineValue(reflect, name, realm.get(Value::object(objectCtor), name));

    // --- console ---
    Object* console = realm.newObject();
    realm.defineValue(global, "console", Value::object(console));
    for (const char* level : { "log", "info", "warn", "error", "debug", "trace" }) {
        std::string lv = level;
        realm.method(console, level, 0, [lv](Realm& r, const Value&, std::span<const Value> args, Object*) {
            std::string text;
            for (size_t i = 0; i < args.size(); ++i)
                text += (i ? " " : "") + inspect(r, args[i]);
            if (r.console)
                r.console(lv, text);
            return Value::undefined();
        });
    }
    for (const char* name : { "group", "groupEnd", "time", "timeEnd", "count", "assert", "table", "dir" }) {
        realm.method(console, name, 0, [](Realm&, const Value&, std::span<const Value>, Object*) { return Value::undefined(); });
    }

    // --- Global functions ---
    realm.defineValue(global, "globalThis", Value::object(global));
    realm.defineValue(global, "NaN", Value::number(std::nan("")));
    realm.defineValue(global, "Infinity", Value::number(INFINITY));
    realm.defineValue(global, "undefined", Value::undefined());
    realm.method(global, "eval", 1, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        if (!arg(args, 0).isString())
            return arg(args, 0);
        auto result = r.evaluate(arg(args, 0).asString(), "eval");
        if (!result)
            r.throwError(ErrorType::SyntaxError, result.error());
        return *result;
    });
    realm.method(global, "encodeURIComponent", 1, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        return Value::string(percentEncode(r.toString(arg(args, 0)), "-_.!~*'()"));
    });
    realm.method(global, "encodeURI", 1, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        return Value::string(percentEncode(r.toString(arg(args, 0)), "-_.!~*'();/?:@&=+$,#"));
    });
    realm.method(global, "decodeURIComponent", 1, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        return Value::string(percentDecode(r, r.toString(arg(args, 0)), ""));
    });
    realm.method(global, "decodeURI", 1, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        return Value::string(percentDecode(r, r.toString(arg(args, 0)), ";/?:@&=+$,#"));
    });
}

} // namespace builtins

void Realm::installBuiltins()
{
    objectPrototype = make<Object>(Class::Object, nullptr);
    Function* fp = make<Function>(objectPrototype);
    fp->native = [](Realm&, const Value&, std::span<const Value>, Object*) { return Value::undefined(); };
    functionPrototype = fp;
    arrayPrototype = make<Object>(Class::Array, objectPrototype);
    stringPrototype = make<Object>(Class::String, objectPrototype);
    stringPrototype->internal = Value::string("");
    numberPrototype = make<Object>(Class::Number, objectPrototype);
    numberPrototype->internal = Value::number(0);
    booleanPrototype = make<Object>(Class::Boolean, objectPrototype);
    booleanPrototype->internal = Value::boolean(false);
    symbolPrototype = make<Object>(Class::Object, objectPrototype);
    errorPrototype = make<Object>(Class::Object, objectPrototype);
    iteratorPrototype = make<Object>(Class::Object, objectPrototype);
    arrayIteratorPrototype = make<Object>(Class::Object, iteratorPrototype);
    mapPrototype = make<Object>(Class::Object, objectPrototype);
    setPrototype = make<Object>(Class::Object, objectPrototype);
    datePrototype = make<Object>(Class::Object, objectPrototype);
    regexpPrototype = make<Object>(Class::Object, objectPrototype);
    promisePrototype = make<Object>(Class::Object, objectPrototype);
    generatorPrototype = make<Object>(Class::Object, iteratorPrototype);
    global = make<Object>(Class::Object, objectPrototype);
    globalScope = make<Environment>(nullptr);

    symbolIterator = newSymbol("Symbol.iterator").asString();
    symbolAsyncIterator = newSymbol("Symbol.asyncIterator").asString();
    symbolHasInstance = newSymbol("Symbol.hasInstance").asString();
    symbolToStringTag = newSymbol("Symbol.toStringTag").asString();
    symbolToPrimitive = newSymbol("Symbol.toPrimitive").asString();

    builtins::installObjects(*this);
    builtins::installText(*this);
    builtins::installRegExp(*this);
    builtins::installPromises(*this);
}

} // namespace talon::js
