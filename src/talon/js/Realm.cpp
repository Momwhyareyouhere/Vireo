// Realm: the heap, property access, conversions and iteration. The
// built-in library is installed by Builtins.cpp.

#include <cmath>
#include <iostream>

#include "talon/js/Realm.h"

#include <unordered_set>

#include "talon/js/Promise.h"

namespace talon::js {

namespace {

const char* errorName(ErrorType type)
{
    switch (type) {
    case ErrorType::Error: return "Error";
    case ErrorType::TypeError: return "TypeError";
    case ErrorType::RangeError: return "RangeError";
    case ErrorType::SyntaxError: return "SyntaxError";
    case ErrorType::ReferenceError: return "ReferenceError";
    case ErrorType::EvalError: return "EvalError";
    case ErrorType::URIError: return "URIError";
    }
    return "Error";
}

// The UTF-16 code unit at `index` as a one-character string.
Value charAt(const JsString& s, size_t index)
{
    if (s.isAscii())
        return Value::string(std::string(1, s.text[index]));
    return Value::string(toUtf8(std::u16string(1, s.unitAt(index))));
}

} // namespace

Realm::Realm()
{
    deadline = std::chrono::steady_clock::time_point::max();
    console = [](std::string_view level, std::string_view text) { std::cerr << "[js " << level << "] " << text << "\n"; };
    installBuiltins();
}

Realm::~Realm() = default;

// ---------------------------------------------------------------------------
// Heap
// ---------------------------------------------------------------------------

void Realm::collectGarbage()
{
    std::vector<Object*> stack;
    auto root = [&](Object* o) {
        if (o)
            stack.push_back(o);
    };
    root(global);
    root(globalScope);
    for (Object* o : { objectPrototype, functionPrototype, arrayPrototype, stringPrototype, numberPrototype, booleanPrototype, symbolPrototype,
                       errorPrototype, iteratorPrototype, arrayIteratorPrototype, mapPrototype, setPrototype, datePrototype, regexpPrototype,
                       promisePrototype })
        root(o);
    for (Object* o : errorPrototypes)
        root(o);
    for (Object* o : errorConstructors)
        root(o);
    root(generatorPrototype);
    for (Object* o : roots)
        root(o);
    if (traceRoots)
        traceRoots(stack);
    for (const Microtask& task : m_microtasks) {
        for (const Value& v : task.roots)
            if (v.isObject())
                stack.push_back(v.asObject());
    }
    for (PromiseObject* p : pendingRejections)
        root(p);
    for (RootedValues* r = m_rooted; r; r = r->m_next) {
        for (const Value& v : r->values)
            if (v.isObject())
                stack.push_back(v.asObject());
    }
    // Paused coroutines hold pointers on their stacks: those are scanned
    // against the set of heap objects.
    std::unordered_set<const void*> heapObjects;
    heapObjects.reserve(m_heap.size());
    for (const auto& o : m_heap)
        heapObjects.insert(o.get());
    setConservativeHeap(&heapObjects);

    while (!stack.empty()) {
        Object* o = stack.back();
        stack.pop_back();
        if (o->marked)
            continue;
        o->marked = true;
        o->trace(stack);
    }
    setConservativeHeap(nullptr);
    // Destroying an unreachable paused coroutine unwinds its stack; that
    // must not see half-destroyed neighbours, so collect them first.
    std::vector<std::unique_ptr<Object>> dead;
    for (auto& o : m_heap) {
        if (!o->marked)
            dead.push_back(std::move(o));
    }
    std::erase_if(m_heap, [](const std::unique_ptr<Object>& o) { return !o; });
    for (auto& o : dead) {
        if (dynamic_cast<CoroutineObject*>(o.get()))
            o.reset();
    }
    dead.clear();
    for (auto& o : m_heap)
        o->marked = false;
    m_allocatedSinceCollect = 0;
}

void Realm::maybeCollectGarbage()
{
    if (m_allocatedSinceCollect > std::max<size_t>(50'000, m_heap.size()))
        collectGarbage();
}

// ---------------------------------------------------------------------------
// Objects
// ---------------------------------------------------------------------------

Object* Realm::newObject() { return make<Object>(Class::Object, objectPrototype); }

Object* Realm::newArray(std::vector<Value> elements)
{
    Object* a = make<Object>(Class::Array, arrayPrototype);
    a->elements = std::move(elements);
    return a;
}

Function* Realm::newFunction(std::string_view name, int length, NativeFunction fn, bool isConstructor)
{
    Function* f = make<Function>(functionPrototype);
    f->native = std::move(fn);
    f->constructor = isConstructor;
    defineValue(f, "length", Value::number(length));
    defineValue(f, "name", Value::string(std::string(name)));
    return f;
}

Function* Realm::method(Object* target, std::string_view name, int length, NativeFunction fn)
{
    std::string key(name);
    std::string shown = isSymbolKey(key) ? "[" + key.substr(key.find(':', 1) + 1) + "]" : key;
    Function* f = newFunction(shown, length, std::move(fn));
    defineValue(target, key, Value::object(f));
    return f;
}

void Realm::defineValue(Object* target, const std::string& key, Value value, bool enumerable)
{
    if ((target->cls == Class::Array || target->cls == Class::Arguments) && (key == "length" || arrayIndex(key))) {
        setProperty(target, key, value, Value::object(target));
        return;
    }
    Property p;
    p.value = std::move(value);
    p.enumerable = enumerable;
    target->properties.set(key, p);
}

void Realm::defineAccessor(Object* target, const std::string& key, NativeFunction getter, NativeFunction setter)
{
    Property p;
    p.accessor = true;
    p.enumerable = false;
    if (getter)
        p.getter = newFunction("get " + key, 0, std::move(getter));
    if (setter)
        p.setter = newFunction("set " + key, 1, std::move(setter));
    target->properties.set(key, p);
}

Object* Realm::newError(ErrorType type, std::string_view message)
{
    auto index = static_cast<size_t>(type);
    Object* e = make<Object>(Class::Error, errorPrototypes[index]);
    defineValue(e, "message", Value::string(std::string(message)));
    defineValue(e, "stack", Value::string(std::string(errorName(type)) + ": " + std::string(message) + "\n    at " + currentScript + ":" + std::to_string(currentLine)));
    return e;
}

void Realm::throwError(ErrorType type, std::string message) { throw ThrowException { Value::object(newError(type, message)) }; }

// ---------------------------------------------------------------------------
// Property access
// ---------------------------------------------------------------------------

Value Realm::getProperty(Object* object, const std::string& key, const Value& receiver)
{
    for (Object* o = object; o; o = o->proto) {
        if (o->cls == Class::Array || o->cls == Class::Arguments) {
            if (key == "length")
                return Value::number(static_cast<double>(o->elements.size()));
            if (auto index = arrayIndex(key); index && *index < o->elements.size())
                return o->elements[*index];
        } else if (o->cls == Class::String && o->internal.isString()) {
            const JsString& s = o->internal.jsString();
            if (key == "length")
                return Value::number(static_cast<double>(s.length()));
            if (auto index = arrayIndex(key); index && *index < s.length())
                return charAt(s, *index);
        } else if (o->cls == Class::Host) {
            Value out;
            if (o->hostGet(*this, key, out))
                return out;
        }
        if (const Property* p = o->properties.find(key)) {
            if (p->accessor)
                return p->getter ? call(Value::object(p->getter), receiver) : Value::undefined();
            return p->value;
        }
    }
    return Value::undefined();
}

Value Realm::get(const Value& base, const std::string& key)
{
    switch (base.type()) {
    case Type::Object:
        return getProperty(base.asObject(), key, base);
    case Type::String: {
        const JsString& s = base.jsString();
        if (key == "length")
            return Value::number(static_cast<double>(s.length()));
        if (auto index = arrayIndex(key)) {
            if (*index < s.length())
                return charAt(s, *index);
            return Value::undefined();
        }
        return getProperty(stringPrototype, key, base);
    }
    case Type::Number:
        return getProperty(numberPrototype, key, base);
    case Type::Boolean:
        return getProperty(booleanPrototype, key, base);
    case Type::Symbol:
        if (key == "description") {
            const std::string& k = base.asString();
            return Value::string(k.substr(k.find(':', 1) + 1));
        }
        return getProperty(symbolPrototype, key, base);
    case Type::Undefined:
    case Type::Null:
        throwError(ErrorType::TypeError, "Cannot read properties of " + toString(base) + " (reading '" + key + "')");
    }
    return Value::undefined();
}

void Realm::setProperty(Object* object, const std::string& key, const Value& value, const Value& receiver)
{
    if (object->cls == Class::Array || object->cls == Class::Arguments) {
        if (key == "length") {
            double n = toNumber(value);
            if (n < 0 || n != std::floor(n) || n > 4294967295.0)
                throwError(ErrorType::RangeError, "Invalid array length");
            if (!object->extensible && n > static_cast<double>(object->elements.size()))
                return;
            object->elements.resize(static_cast<size_t>(n));
            return;
        }
        if (auto index = arrayIndex(key)) {
            if (*index < object->elements.size()) {
                if (!object->frozen)
                    object->elements[*index] = value;
                return;
            }
            // Grow densely, unless that would be absurd (a[1e9] = x).
            if (*index < object->elements.size() + 1'000'000 && object->extensible) {
                object->elements.resize(static_cast<size_t>(*index) + 1);
                object->elements[*index] = value;
                return;
            }
        }
    } else if (object->cls == Class::Host) {
        if (object->hostSet(*this, key, value))
            return;
    }
    for (Object* o = object; o; o = o->proto) {
        Property* p = o->properties.find(key);
        if (!p) {
            if (o->cls == Class::Host && o != object) {
                // A setter defined by the host on a prototype.
            }
            continue;
        }
        if (p->accessor) {
            if (p->setter) {
                Value args[] = { value };
                call(Value::object(p->setter), receiver, args);
            }
            return;
        }
        if (!p->writable)
            return;
        if (o == object) {
            p->value = value;
            return;
        }
        break;
    }
    if (!object->extensible)
        return;
    Property p;
    p.value = value;
    object->properties.set(key, p);
}

void Realm::set(const Value& base, const std::string& key, const Value& value)
{
    if (base.isObject()) {
        setProperty(base.asObject(), key, value, base);
        return;
    }
    if (base.isNullish())
        throwError(ErrorType::TypeError, "Cannot set properties of " + toString(base) + " (setting '" + key + "')");
    // Setting a property on a primitive does nothing (unless a setter exists).
}

bool Realm::hasProperty(Object* object, const std::string& key)
{
    for (Object* o = object; o; o = o->proto) {
        if ((o->cls == Class::Array || o->cls == Class::Arguments) && (key == "length" || (arrayIndex(key) && *arrayIndex(key) < o->elements.size())))
            return true;
        if (o->cls == Class::String && o->internal.isString()) {
            if (key == "length" || (arrayIndex(key) && *arrayIndex(key) < o->internal.jsString().length()))
                return true;
        }
        if (o->cls == Class::Host) {
            Value out;
            if (o->hostGet(*this, key, out))
                return true;
        }
        if (o->properties.find(key))
            return true;
    }
    return false;
}

bool Realm::deleteProperty(Object* object, const std::string& key)
{
    if (object->cls == Class::Array) {
        if (auto index = arrayIndex(key); index && *index < object->elements.size()) {
            object->elements[*index] = Value::undefined();
            return true;
        }
    }
    Property* p = object->properties.find(key);
    if (!p)
        return true;
    if (!p->configurable)
        return false;
    object->properties.remove(key);
    return true;
}

std::vector<std::string> Realm::ownKeys(Object* object, bool includeNonEnumerable, bool includeSymbols)
{
    std::vector<std::string> keys;
    if (object->cls == Class::Array || object->cls == Class::Arguments) {
        for (size_t i = 0; i < object->elements.size(); ++i)
            keys.push_back(std::to_string(i));
        if (includeNonEnumerable)
            keys.push_back("length");
    } else if (object->cls == Class::String && object->internal.isString()) {
        for (size_t i = 0; i < object->internal.jsString().length(); ++i)
            keys.push_back(std::to_string(i));
    } else if (object->cls == Class::Host) {
        object->hostKeys(keys);
    }
    // Integer-like keys come first, in numeric order.
    std::vector<std::pair<uint32_t, std::string>> integers;
    std::vector<std::string> others;
    object->properties.forEach([&](const std::string& key, const Property& p) {
        if (!includeNonEnumerable && !p.enumerable)
            return;
        if (isSymbolKey(key)) {
            if (includeSymbols)
                others.push_back(key);
            return;
        }
        if (auto index = arrayIndex(key))
            integers.push_back({ *index, key });
        else
            others.push_back(key);
    });
    std::sort(integers.begin(), integers.end());
    for (auto& [i, key] : integers)
        keys.push_back(std::move(key));
    for (auto& key : others)
        keys.push_back(std::move(key));
    return keys;
}

// ---------------------------------------------------------------------------
// Conversions
// ---------------------------------------------------------------------------

bool Realm::toBoolean(const Value& v)
{
    switch (v.type()) {
    case Type::Undefined:
    case Type::Null:
        return false;
    case Type::Boolean:
        return v.asBoolean();
    case Type::Number:
        return v.asNumber() != 0 && !std::isnan(v.asNumber());
    case Type::String:
        return !v.asString().empty();
    case Type::Symbol:
    case Type::Object:
        return true;
    }
    return false;
}

Value Realm::toPrimitive(const Value& v, std::string_view hint)
{
    if (!v.isObject())
        return v;
    Value exotic = getProperty(v.asObject(), symbolToPrimitive, v);
    if (isCallable(exotic)) {
        Value args[] = { Value::string(std::string(hint)) };
        Value result = call(exotic, v, args);
        if (!result.isObject())
            return result;
        throwError(ErrorType::TypeError, "Cannot convert object to primitive value");
    }
    if (hint == "default" && v.asObject()->cls == Class::Date)
        hint = "string";
    const char* order[2] = { "valueOf", "toString" };
    if (hint == "string")
        std::swap(order[0], order[1]);
    for (const char* name : order) {
        Value fn = getProperty(v.asObject(), name, v);
        if (isCallable(fn)) {
            Value result = call(fn, v);
            if (!result.isObject())
                return result;
        }
    }
    throwError(ErrorType::TypeError, "Cannot convert object to primitive value");
}

double Realm::toNumber(const Value& v)
{
    switch (v.type()) {
    case Type::Undefined:
        return std::nan("");
    case Type::Null:
        return 0;
    case Type::Boolean:
        return v.asBoolean() ? 1 : 0;
    case Type::Number:
        return v.asNumber();
    case Type::String:
        return stringToNumber(v.asString());
    case Type::Symbol:
        throwError(ErrorType::TypeError, "Cannot convert a Symbol value to a number");
    case Type::Object:
        return toNumber(toPrimitive(v, "number"));
    }
    return std::nan("");
}

std::string Realm::toString(const Value& v)
{
    switch (v.type()) {
    case Type::Undefined:
        return "undefined";
    case Type::Null:
        return "null";
    case Type::Boolean:
        return v.asBoolean() ? "true" : "false";
    case Type::Number:
        return numberToString(v.asNumber());
    case Type::String:
        return v.asString();
    case Type::Symbol:
        throwError(ErrorType::TypeError, "Cannot convert a Symbol value to a string");
    case Type::Object:
        return toString(toPrimitive(v, "string"));
    }
    return {};
}

std::string Realm::toPropertyKey(const Value& v)
{
    if (v.isString())
        return v.asString();
    if (v.isSymbol())
        return v.asString();
    if (v.isNumber())
        return numberToString(v.asNumber());
    Value p = toPrimitive(v, "string");
    return p.isSymbol() ? p.asString() : toString(p);
}

Object* Realm::toObject(const Value& v)
{
    switch (v.type()) {
    case Type::Object:
        return v.asObject();
    case Type::Undefined:
    case Type::Null:
        throwError(ErrorType::TypeError, "Cannot convert undefined or null to object");
    case Type::Boolean: {
        Object* o = make<Object>(Class::Boolean, booleanPrototype);
        o->internal = v;
        return o;
    }
    case Type::Number: {
        Object* o = make<Object>(Class::Number, numberPrototype);
        o->internal = v;
        return o;
    }
    case Type::String: {
        Object* o = make<Object>(Class::String, stringPrototype);
        o->internal = v;
        return o;
    }
    case Type::Symbol: {
        Object* o = make<Object>(Class::Symbol, symbolPrototype);
        o->internal = v;
        return o;
    }
    }
    return nullptr;
}

int32_t Realm::toInt32(const Value& v) { return static_cast<int32_t>(toUint32(v)); }

uint32_t Realm::toUint32(const Value& v)
{
    double n = v.isNumber() ? v.asNumber() : toNumber(v);
    if (std::isnan(n) || std::isinf(n))
        return 0;
    double m = std::fmod(std::trunc(n), 4294967296.0);
    if (m < 0)
        m += 4294967296.0;
    return static_cast<uint32_t>(m);
}

double Realm::toIntegerOrInfinity(const Value& v)
{
    double n = toNumber(v);
    if (std::isnan(n))
        return 0;
    return std::trunc(n);
}

bool Realm::strictEquals(const Value& a, const Value& b)
{
    if (a.type() != b.type())
        return false;
    switch (a.type()) {
    case Type::Undefined:
    case Type::Null:
        return true;
    case Type::Boolean:
        return a.asBoolean() == b.asBoolean();
    case Type::Number:
        return a.asNumber() == b.asNumber();
    case Type::String:
    case Type::Symbol:
        return a.stringPointer() == b.stringPointer() || a.asString() == b.asString();
    case Type::Object:
        return a.asObject() == b.asObject();
    }
    return false;
}

bool Realm::looseEquals(const Value& a, const Value& b)
{
    if (a.type() == b.type())
        return strictEquals(a, b);
    if (a.isNullish() && b.isNullish())
        return true;
    if (a.isNullish() || b.isNullish())
        return false;
    if (a.isNumber() && b.isString())
        return a.asNumber() == toNumber(b);
    if (a.isString() && b.isNumber())
        return toNumber(a) == b.asNumber();
    if (a.isBoolean())
        return looseEquals(Value::number(a.asBoolean() ? 1 : 0), b);
    if (b.isBoolean())
        return looseEquals(a, Value::number(b.asBoolean() ? 1 : 0));
    if ((a.isNumber() || a.isString() || a.isSymbol()) && b.isObject())
        return looseEquals(a, toPrimitive(b));
    if (a.isObject() && (b.isNumber() || b.isString() || b.isSymbol()))
        return looseEquals(toPrimitive(a), b);
    return false;
}

bool Realm::sameValueZero(const Value& a, const Value& b)
{
    if (a.isNumber() && b.isNumber() && std::isnan(a.asNumber()) && std::isnan(b.asNumber()))
        return true;
    return strictEquals(a, b);
}

std::string Realm::typeOf(const Value& v)
{
    switch (v.type()) {
    case Type::Undefined: return "undefined";
    case Type::Null: return "object";
    case Type::Boolean: return "boolean";
    case Type::Number: return "number";
    case Type::String: return "string";
    case Type::Symbol: return "symbol";
    case Type::Object: return v.asObject()->isCallable() ? "function" : "object";
    }
    return "undefined";
}

std::string Realm::describe(const Value& v)
{
    switch (v.type()) {
    case Type::String: {
        std::string s = v.asString();
        if (s.size() > 30)
            s = s.substr(0, 27) + "...";
        return "\"" + s + "\"";
    }
    case Type::Symbol:
        return "Symbol()";
    case Type::Object:
        if (v.asObject()->isCallable())
            return "function " + toString(getProperty(v.asObject(), "name", v));
        return v.asObject()->cls == Class::Array ? "array" : "object";
    default:
        return toString(v);
    }
}

// ---------------------------------------------------------------------------
// Symbols and iteration
// ---------------------------------------------------------------------------

Value Realm::newSymbol(std::string_view description)
{
    std::string key = std::string(1, kSymbolPrefix) + std::to_string(++m_symbolCounter) + ":" + std::string(description);
    return Value::symbol(std::make_shared<const JsString>(std::move(key)));
}

Value Realm::makeIterator(Value target, Iterator::Kind kind)
{
    Iterator* it = make<Iterator>(arrayIteratorPrototype);
    it->target = std::move(target);
    it->kind = kind;
    return Value::object(it);
}

void Realm::iterate(const Value& iterable, const std::function<bool(const Value&)>& each)
{
    if (iterable.isString()) {
        // By code point.
        const std::string& s = iterable.asString();
        for (size_t i = 0; i < s.size();) {
            auto c = static_cast<unsigned char>(s[i]);
            size_t n = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
            if (!each(Value::string(s.substr(i, n))))
                return;
            i += n;
        }
        return;
    }
    if (iterable.isObject()) {
        Object* o = iterable.asObject();
        Value method = getProperty(o, symbolIterator, iterable);
        Value builtin = getProperty(arrayPrototype, symbolIterator, Value::object(arrayPrototype));
        if ((o->cls == Class::Array || o->cls == Class::Arguments) && method.isObject() && builtin.isObject() && method.asObject() == builtin.asObject()) {
            for (size_t i = 0; i < o->elements.size(); ++i) { // live: the array may grow
                if (!each(o->elements[i]))
                    return;
            }
            return;
        }
        if (isCallable(method)) {
            Value iterator = call(method, iterable);
            Value next = get(iterator, "next");
            for (;;) {
                checkInterrupt();
                Value result = call(next, iterator);
                if (!result.isObject())
                    throwError(ErrorType::TypeError, "Iterator result is not an object");
                if (toBoolean(get(result, "done")))
                    return;
                if (!each(get(result, "value"))) {
                    Value ret = get(iterator, "return");
                    if (isCallable(ret))
                        call(ret, iterator);
                    return;
                }
            }
        }
    }
    throwError(ErrorType::TypeError, describe(iterable) + " is not iterable");
}

} // namespace talon::js
