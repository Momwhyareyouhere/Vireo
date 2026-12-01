#pragma once

#include <chrono>
#include <deque>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "talon/js/Ast.h"
#include "talon/js/Value.h"

namespace talon::js {

enum class ErrorType { Error, TypeError, RangeError, SyntaxError, ReferenceError, EvalError, URIError };

class CoroutineObject;
class PromiseObject;

// Values the interpreter holds in a C++ vector while evaluating (call
// arguments, array literals...). A paused async function keeps them alive
// across `await`, so the garbage collector must see them.
class RootedValues {
public:
    explicit RootedValues(Realm& realm);
    ~RootedValues();
    RootedValues(const RootedValues&) = delete;
    RootedValues& operator=(const RootedValues&) = delete;
    std::vector<Value> values;

private:
    friend class Realm;
    Realm& m_realm;
    RootedValues* m_prev = nullptr;
    RootedValues* m_next = nullptr;
};

// One JavaScript world: a global object, the built-ins, and a heap of
// objects. Not thread-safe; a page uses one realm on one thread.
class Realm {
public:
    Realm();
    ~Realm();
    Realm(const Realm&) = delete;
    Realm& operator=(const Realm&) = delete;

    // Runs a script. On an uncaught exception returns its message
    // ("TypeError: x is not a function (script:3)").
    std::expected<Value, std::string> evaluate(std::string_view source, std::string name = "script");

    // console.log and friends write here (default: stderr).
    std::function<void(std::string_view level, std::string_view text)> console;

    // Scripts that run longer than this are stopped (0 = no limit).
    std::chrono::milliseconds timeLimit { 5000 };

    // --- Heap ---
    template<typename T, typename... Args>
    T* make(Args&&... args)
    {
        auto object = std::make_unique<T>(std::forward<Args>(args)...);
        T* raw = object.get();
        m_heap.push_back(std::move(object));
        ++m_allocatedSinceCollect;
        return raw;
    }
    // Frees unreachable objects. Only call when no script is running.
    void collectGarbage();
    // Collects if enough has been allocated since the last time.
    void maybeCollectGarbage();
    size_t heapSize() const { return m_heap.size(); }
    // Extra roots (kept alive while registered), e.g. event listeners.
    std::unordered_set<Object*> roots;
    // Called during collection to report objects the embedder keeps alive.
    std::function<void(std::vector<Object*>&)> traceRoots;

    // --- Objects ---
    Object* newObject();
    Object* newArray(std::vector<Value> elements = {});
    Function* newFunction(std::string_view name, int length, NativeFunction fn, bool constructor = false);
    Object* newError(ErrorType type, std::string_view message);
    // Defines a method (non-enumerable) on an object.
    Function* method(Object* target, std::string_view name, int length, NativeFunction fn);
    void defineValue(Object* target, const std::string& key, Value value, bool enumerable = false);
    void defineAccessor(Object* target, const std::string& key, NativeFunction getter, NativeFunction setter = {});

    // --- Operations ---
    Value get(const Value& base, const std::string& key);
    Value getProperty(Object* object, const std::string& key, const Value& receiver);
    void set(const Value& base, const std::string& key, const Value& value);
    void setProperty(Object* object, const std::string& key, const Value& value, const Value& receiver);
    bool hasProperty(Object* object, const std::string& key);
    bool deleteProperty(Object* object, const std::string& key);
    // Own enumerable string keys in order (integer keys first for arrays).
    std::vector<std::string> ownKeys(Object* object, bool includeNonEnumerable = false, bool includeSymbols = false);

    Value call(const Value& function, const Value& thisValue, std::span<const Value> args = {});
    Value construct(const Value& constructor, std::span<const Value> args, Object* newTarget = nullptr);
    bool isCallable(const Value& v) const { return v.isObject() && v.asObject()->isCallable(); }

    [[noreturn]] void throwError(ErrorType type, std::string message);

    // --- Conversions ---
    bool toBoolean(const Value& v);
    double toNumber(const Value& v);
    std::string toString(const Value& v);
    Value toPrimitive(const Value& v, std::string_view hint = "default");
    Object* toObject(const Value& v);
    std::string toPropertyKey(const Value& v);
    int32_t toInt32(const Value& v);
    uint32_t toUint32(const Value& v);
    double toIntegerOrInfinity(const Value& v);
    bool strictEquals(const Value& a, const Value& b);
    bool looseEquals(const Value& a, const Value& b);
    bool sameValueZero(const Value& a, const Value& b);
    std::string typeOf(const Value& v);
    // "x is not a function" messages describe values briefly.
    std::string describe(const Value& v);

    // Iteration (arrays, strings, Map, Set, anything with [Symbol.iterator]).
    void iterate(const Value& iterable, const std::function<bool(const Value&)>& each);
    Value makeIterator(Value target, Iterator::Kind kind);

    // Symbols: well-known ones are created once.
    Value newSymbol(std::string_view description);
    std::string symbolIterator, symbolAsyncIterator, symbolHasInstance, symbolToStringTag, symbolToPrimitive;

    // Stops long-running scripts (called in loops and calls).
    void checkInterrupt();

    // --- Jobs ---
    // Microtasks (promise reactions, queueMicrotask) run after each script
    // and each task, until none are left.
    void enqueueMicrotask(std::function<void()> job, std::vector<Value> jobRoots = {});
    void runMicrotasks();
    // Promises rejected with nobody listening are reported after the microtasks.
    std::vector<PromiseObject*> pendingRejections;
    // The async function or generator body running now (nullptr if none).
    CoroutineObject* currentCoroutine = nullptr;
    // Starts a task from outside (an event, a timer): resets the time limit.
    void beginTask();

    // --- Built-in prototypes and constructors ---
    Object* global = nullptr;
    Object* objectPrototype = nullptr;
    Object* functionPrototype = nullptr;
    Object* arrayPrototype = nullptr;
    Object* stringPrototype = nullptr;
    Object* numberPrototype = nullptr;
    Object* booleanPrototype = nullptr;
    Object* symbolPrototype = nullptr;
    Object* errorPrototype = nullptr;
    Object* iteratorPrototype = nullptr;
    Object* arrayIteratorPrototype = nullptr;
    Object* mapPrototype = nullptr;
    Object* setPrototype = nullptr;
    Object* datePrototype = nullptr;
    Object* regexpPrototype = nullptr;
    Object* promisePrototype = nullptr;
    Object* generatorPrototype = nullptr;
    Object* errorPrototypes[7] = {};
    Object* errorConstructors[7] = {};

    // The interpreter's state (used by Interpreter.cpp).
    Environment* globalScope = nullptr; // let/const/class at the top level of scripts
    int currentLine = 0;
    std::string currentScript;
    int callDepth = 0;
    std::chrono::steady_clock::time_point deadline {};
    size_t interruptCounter = 0;
    std::vector<std::shared_ptr<const Program>> programs; // scripts run so far (their functions point into them)

private:
    friend class RootedValues;
    void installBuiltins();
    struct Microtask {
        std::function<void()> run;
        std::vector<Value> roots;
    };
    std::deque<Microtask> m_microtasks;
    bool m_runningMicrotasks = false;
    RootedValues* m_rooted = nullptr;
    std::vector<std::unique_ptr<Object>> m_heap;
    size_t m_allocatedSinceCollect = 0;
    size_t m_symbolCounter = 0;
};

std::u16string toUtf16(std::string_view s);
std::string toUtf8(std::u16string_view s);

// Number::toString: the shortest text that reads back as the same number.
std::string numberToString(double n);
// Parses a numeric string the way Number("...") does (NaN if not one).
double stringToNumber(std::string_view text);
// Array index from a property key, if it is one.
std::optional<uint32_t> arrayIndex(std::string_view key);

} // namespace talon::js
