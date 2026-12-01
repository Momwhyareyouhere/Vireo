#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

// Talon's JavaScript engine: values, objects and the property tables they
// share. Objects live on the Realm's garbage-collected heap.
namespace talon::js {

class Object;
class Realm;

enum class Type : uint8_t { Undefined, Null, Boolean, Number, String, Symbol, Object };

// String contents: UTF-8, plus what JavaScript's UTF-16 indexing needs,
// worked out once per string (ASCII strings index by byte).
class JsString {
public:
    explicit JsString(std::string s) : text(std::move(s)) {}
    std::string text;
    bool isAscii() const;
    // Length and code units in UTF-16, as JavaScript counts them.
    size_t length() const;
    char16_t unitAt(size_t index) const;
    const std::u16string& utf16() const;

private:
    mutable signed char m_ascii = -1;
    mutable std::unique_ptr<std::u16string> m_utf16;
};

// A JavaScript value. Strings are immutable and shared; objects are owned by
// the heap (a Value just points at one).
class Value {
public:
    Value() = default;
    static Value undefined() { return {}; }
    static Value null()
    {
        Value v;
        v.m_type = Type::Null;
        return v;
    }
    static Value boolean(bool b)
    {
        Value v;
        v.m_type = Type::Boolean;
        v.m_bool = b;
        return v;
    }
    static Value number(double n)
    {
        Value v;
        v.m_type = Type::Number;
        v.m_number = n;
        return v;
    }
    static Value string(std::string s)
    {
        Value v;
        v.m_type = Type::String;
        v.m_string = std::make_shared<const JsString>(std::move(s));
        return v;
    }
    static Value string(std::shared_ptr<const JsString> s)
    {
        Value v;
        v.m_type = Type::String;
        v.m_string = std::move(s);
        return v;
    }
    // A symbol is identified by its key (a string that can't clash with
    // ordinary property names) and shows its description.
    static Value symbol(std::shared_ptr<const JsString> key)
    {
        Value v;
        v.m_type = Type::Symbol;
        v.m_string = std::move(key);
        return v;
    }
    static Value object(Object* o)
    {
        Value v;
        v.m_type = o ? Type::Object : Type::Null;
        v.m_object = o;
        return v;
    }

    Type type() const { return m_type; }
    bool isUndefined() const { return m_type == Type::Undefined; }
    bool isNull() const { return m_type == Type::Null; }
    bool isNullish() const { return m_type == Type::Undefined || m_type == Type::Null; }
    bool isBoolean() const { return m_type == Type::Boolean; }
    bool isNumber() const { return m_type == Type::Number; }
    bool isString() const { return m_type == Type::String; }
    bool isSymbol() const { return m_type == Type::Symbol; }
    bool isObject() const { return m_type == Type::Object; }

    bool asBoolean() const { return m_bool; }
    double asNumber() const { return m_number; }
    const std::string& asString() const { return m_string->text; }
    const JsString& jsString() const { return *m_string; }
    const std::shared_ptr<const JsString>& stringPointer() const { return m_string; }
    Object* asObject() const { return m_object; }

private:
    Type m_type = Type::Undefined;
    bool m_bool = false;
    union {
        double m_number = 0;
        Object* m_object;
    };
    std::shared_ptr<const JsString> m_string;
};

// Symbol keys start with this byte, which no source text can produce in an
// identifier, so they never clash with string keys.
inline constexpr char kSymbolPrefix = '\x01';
inline bool isSymbolKey(std::string_view key) { return !key.empty() && key[0] == kSymbolPrefix; }

struct Property {
    Value value;
    Object* getter = nullptr;
    Object* setter = nullptr;
    bool accessor = false;
    bool writable = true;
    bool enumerable = true;
    bool configurable = true;
};

// Properties in insertion order; small tables are searched linearly, big
// ones get a hash index.
class PropertyTable {
public:
    Property* find(std::string_view key);
    const Property* find(std::string_view key) const;
    Property& set(const std::string& key, Property property);
    bool remove(std::string_view key);
    size_t size() const { return m_entries.size(); }

    template<typename F>
    void forEach(F&& f) const
    {
        for (const auto& [key, property] : m_entries)
            f(key, property);
    }
    std::vector<std::string> keys() const;

private:
    void buildIndex();
    std::vector<std::pair<std::string, Property>> m_entries;
    std::unique_ptr<std::unordered_map<std::string_view, size_t>> m_index;
};

enum class Class : uint8_t {
    Object, Array, Function, Error, Boolean, Number, String, Symbol, Date, RegExp, Map, Set, Arguments, Environment, Iterator, Promise, Host,
};

class Object {
public:
    explicit Object(Class c, Object* prototype) : cls(c), proto(prototype) {}
    virtual ~Object() = default;
    Object(const Object&) = delete;
    Object& operator=(const Object&) = delete;

    Class cls;
    Object* proto;
    bool extensible = true;
    bool frozen = false; // Object.freeze: elements can't change either
    bool marked = false;
    PropertyTable properties;
    std::vector<Value> elements; // Array and Arguments: the indexed elements
    Value internal;              // a wrapper's primitive, a Date's time, ...

    virtual bool isCallable() const { return false; }
    // Pushes every object this one references (for the garbage collector).
    virtual void trace(std::vector<Object*>& out) const;

    // Host objects (the DOM) answer property access themselves first.
    virtual bool hostGet(Realm&, const std::string& /*key*/, Value& /*out*/) { return false; }
    virtual bool hostSet(Realm&, const std::string& /*key*/, const Value& /*value*/) { return false; }
    virtual void hostKeys(std::vector<std::string>& /*out*/) {}
};

class Environment;
struct Node;
struct Program;

using NativeFunction = std::function<Value(Realm&, const Value& thisValue, std::span<const Value> args, Object* newTarget)>;

class Function final : public Object {
public:
    explicit Function(Object* prototype) : Object(Class::Function, prototype) {}
    bool isCallable() const override { return true; }
    void trace(std::vector<Object*>& out) const override;

    // A script function: its code and the scope it closes over.
    const Node* node = nullptr;
    std::shared_ptr<const Program> program; // keeps the code alive
    Environment* scope = nullptr;
    bool arrow = false;
    bool strict = false;
    bool classConstructor = false;
    bool derived = false;             // class ... extends: `this` comes from super()
    Object* homeObject = nullptr;     // for super.method()
    std::vector<std::pair<std::string, const Node*>> fields; // class constructor: instance fields and their initializers
    bool defaultConstructor = false;  // class without a constructor: passes arguments to super()
    // A built-in function.
    NativeFunction native;
    bool constructor = false; // can be called with new
    // A bound function (Function.prototype.bind).
    Object* boundTarget = nullptr;
    Value boundThis;
    std::vector<Value> boundArgs;
};

class Environment final : public Object {
public:
    explicit Environment(Environment* parentScope) : Object(Class::Environment, nullptr), parent(parentScope) {}
    void trace(std::vector<Object*>& out) const override;

    struct Binding {
        Value value;
        bool constant = false;
    };
    Environment* parent;
    std::unordered_map<std::string, Binding> bindings;
    bool functionScope = false; // a function's own scope (where `var` goes)
    // Function scopes (not arrows) hold `this`, the function and new.target.
    bool hasThis = false;
    Value thisValue;
    Function* function = nullptr;
    Object* newTarget = nullptr;

    Binding* lookupHere(const std::string& name)
    {
        auto it = bindings.find(name);
        return it == bindings.end() ? nullptr : &it->second;
    }
};

// Map and Set: entries in insertion order, keyed by SameValueZero.
class Collection final : public Object {
public:
    Collection(Class c, Object* prototype) : Object(c, prototype) {}
    void trace(std::vector<Object*>& out) const override;
    std::vector<std::pair<Value, Value>> entries; // removed entries are marked by `removed`
    std::vector<bool> removed;
    std::unordered_map<std::string, size_t> index; // key fingerprint -> entry
    size_t live = 0;
};

// Iterators over arrays, strings, maps and sets.
class Iterator final : public Object {
public:
    explicit Iterator(Object* prototype) : Object(Class::Iterator, prototype) {}
    void trace(std::vector<Object*>& out) const override;
    enum class Kind { Keys, Values, Entries } kind = Kind::Values;
    Value target;
    size_t position = 0;
    bool done = false;
};

// Objects owned by the embedder (DOM wrappers): `host` points at the native
// object; `traceHost` reports objects it keeps alive.
class HostObject : public Object {
public:
    HostObject(Object* prototype, void* hostPointer, int hostKind) : Object(Class::Host, prototype), host(hostPointer), kind(hostKind) {}
    void* host;
    int kind;
};

// A JavaScript exception travelling through C++.
struct ThrowException {
    Value value;
};

// Stops a script that runs too long (not catchable by the script).
struct Terminated {};

} // namespace talon::js
