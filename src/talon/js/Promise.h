#pragma once

#include <functional>
#include <unordered_set>

#include "talon/js/Fiber.h"
#include "talon/js/Realm.h"

namespace talon::js {

class PromiseObject final : public Object {
public:
    explicit PromiseObject(Object* prototype) : Object(Class::Promise, prototype) {}
    void trace(std::vector<Object*>& out) const override;

    enum class State { Pending, Fulfilled, Rejected };
    State state = State::Pending;
    Value result;
    bool handled = false; // someone is listening (for "unhandled rejection" reports)

    struct Reaction {
        Value onFulfilled, onRejected;     // from then()
        PromiseObject* derived = nullptr;  // the promise then() returned
        std::function<void(Realm&, bool fulfilled, const Value&)> native; // engine-internal listeners
        Value keepAlive;                   // what `native` needs kept alive
    };
    std::vector<Reaction> reactions;
};

PromiseObject* newPromise(Realm& realm, Object* prototype = nullptr);
// Resolving follows thenables: resolve(p, otherPromise) adopts its outcome.
void resolvePromise(Realm& realm, PromiseObject* promise, const Value& value);
void rejectPromise(Realm& realm, PromiseObject* promise, const Value& reason);
// Promise.resolve(value): the value itself if it's a promise.
PromiseObject* toPromise(Realm& realm, const Value& value);
// Calls `callback` (in a microtask) when the promise settles.
void whenSettled(Realm& realm, PromiseObject* promise, std::function<void(Realm&, bool fulfilled, const Value&)> callback, Value keepAlive);

// A function body running on its own stack: async functions and generators.
class CoroutineObject final : public Object {
public:
    CoroutineObject(Realm& realm, std::function<Value()> body);
    ~CoroutineObject() override;
    void trace(std::vector<Object*>& out) const override;

    enum class Mode { Next, Throw, Return, Cancel };
    // Resumer side: runs until the body suspends or finishes.
    void resume(const Value& sent, Mode mode);
    // Body side: hands `out` to the resumer and waits; returns what the
    // next resume() sends (or throws, for Throw/Return/Cancel).
    Value suspend(const Value& out);

    bool started() const { return m_fiber.started(); }
    bool running() const { return m_fiber.running(); }
    bool done = false;
    bool threw = false;
    Value value;                     // the yielded, returned or thrown value
    std::vector<Value> keep;         // the body's captured values (arguments...)
    PromiseObject* promise = nullptr; // async functions: settled when the body finishes
    bool isAsync = false;
    const char* stackLimit() const { return m_fiber.stackLimit(); }

    // Settles `promise` from the finished body.
    void settle();

private:
    Realm& m_realm;
    Fiber m_fiber;
    Value m_sent;
    Mode m_mode = Mode::Next;
    int m_depth;
};

struct CoroutineCancelled {};

// During a collection: the set of heap objects, so coroutine stacks can be
// scanned for pointers to them.
void setConservativeHeap(const std::unordered_set<const void*>* objects);
struct GeneratorReturn {
    Value value;
};

class GeneratorObject final : public Object {
public:
    explicit GeneratorObject(Object* prototype) : Object(Class::Iterator, prototype) {}
    void trace(std::vector<Object*>& out) const override;
    CoroutineObject* coroutine = nullptr;
};

} // namespace talon::js
