// Promises, microtasks, coroutines (async functions, generators) and the
// Promise and generator built-ins.

#include "talon/js/Promise.h"

#include <cstring>
#include <unordered_set>

#include "talon/js/Builtins.h"

namespace talon::js {

using builtins::arg;

// The heap's objects during a collection, for scanning coroutine stacks.
thread_local const std::unordered_set<const void*>* t_heapObjects = nullptr;

void setConservativeHeap(const std::unordered_set<const void*>* objects) { t_heapObjects = objects; }

namespace {

void push(std::vector<Object*>& out, const Value& v)
{
    if (v.isObject())
        out.push_back(v.asObject());
}

// Every pointer-sized word in [from, to) that points at a heap object.
void scanMemory(const void* from, const void* to, std::vector<Object*>& out)
{
    if (!t_heapObjects)
        return;
    auto a = reinterpret_cast<uintptr_t>(from), b = reinterpret_cast<uintptr_t>(to);
    a = (a + sizeof(void*) - 1) & ~(sizeof(void*) - 1);
    for (uintptr_t p = a; p + sizeof(void*) <= b; p += sizeof(void*)) {
        const void* word;
        std::memcpy(&word, reinterpret_cast<const void*>(p), sizeof word);
        if (t_heapObjects->contains(word))
            out.push_back(const_cast<Object*>(static_cast<const Object*>(word)));
    }
}

} // namespace

// ---------------------------------------------------------------------------
// Realm: microtasks, rooted values, tasks
// ---------------------------------------------------------------------------

RootedValues::RootedValues(Realm& realm) : m_realm(realm)
{
    m_next = realm.m_rooted;
    if (m_next)
        m_next->m_prev = this;
    realm.m_rooted = this;
}

RootedValues::~RootedValues()
{
    if (m_prev)
        m_prev->m_next = m_next;
    else
        m_realm.m_rooted = m_next;
    if (m_next)
        m_next->m_prev = m_prev;
}

void Realm::enqueueMicrotask(std::function<void()> job, std::vector<Value> jobRoots) { m_microtasks.push_back({ std::move(job), std::move(jobRoots) }); }

void Realm::runMicrotasks()
{
    if (m_runningMicrotasks)
        return;
    m_runningMicrotasks = true;
    while (!m_microtasks.empty()) {
        Microtask task = std::move(m_microtasks.front());
        m_microtasks.pop_front();
        try {
            task.run();
        } catch (ThrowException& e) {
            if (console)
                console("error", "Uncaught " + builtins::inspect(*this, e.value));
        } catch (Terminated&) {
            if (console)
                console("error", "script stopped: it ran too long");
            callDepth = 0;
        }
    }
    m_runningMicrotasks = false;
    for (PromiseObject* p : pendingRejections) {
        if (!p->handled && console)
            console("error", "Uncaught (in promise) " + builtins::inspect(*this, p->result));
    }
    pendingRejections.clear();
}

void Realm::beginTask()
{
    deadline = timeLimit.count() > 0 ? std::chrono::steady_clock::now() + timeLimit : std::chrono::steady_clock::time_point::max();
}

// ---------------------------------------------------------------------------
// Promises
// ---------------------------------------------------------------------------

void PromiseObject::trace(std::vector<Object*>& out) const
{
    Object::trace(out);
    push(out, result);
    for (const Reaction& r : reactions) {
        push(out, r.onFulfilled);
        push(out, r.onRejected);
        if (r.derived)
            out.push_back(r.derived);
        push(out, r.keepAlive);
    }
}

PromiseObject* newPromise(Realm& realm, Object* prototype) { return realm.make<PromiseObject>(prototype ? prototype : realm.promisePrototype); }

namespace {

void runReaction(Realm& realm, const PromiseObject::Reaction& reaction, bool fulfilled, const Value& value)
{
    if (reaction.native) {
        reaction.native(realm, fulfilled, value);
        return;
    }
    const Value& handler = fulfilled ? reaction.onFulfilled : reaction.onRejected;
    if (!realm.isCallable(handler)) {
        if (reaction.derived) {
            if (fulfilled)
                resolvePromise(realm, reaction.derived, value);
            else
                rejectPromise(realm, reaction.derived, value);
        }
        return;
    }
    try {
        Value args[] = { value };
        Value result = realm.call(handler, Value::undefined(), args);
        if (reaction.derived)
            resolvePromise(realm, reaction.derived, result);
    } catch (ThrowException& e) {
        if (reaction.derived)
            rejectPromise(realm, reaction.derived, e.value);
        else
            throw;
    }
}

void scheduleReaction(Realm& realm, PromiseObject* promise, PromiseObject::Reaction reaction)
{
    bool fulfilled = promise->state == PromiseObject::State::Fulfilled;
    Value result = promise->result;
    std::vector<Value> roots { Value::object(promise), reaction.onFulfilled, reaction.onRejected, reaction.keepAlive, result };
    if (reaction.derived)
        roots.push_back(Value::object(reaction.derived));
    realm.enqueueMicrotask([&realm, reaction = std::move(reaction), fulfilled, result] { runReaction(realm, reaction, fulfilled, result); }, std::move(roots));
}

void settle(Realm& realm, PromiseObject* promise, PromiseObject::State state, const Value& value)
{
    if (promise->state != PromiseObject::State::Pending)
        return;
    promise->state = state;
    promise->result = value;
    auto reactions = std::move(promise->reactions);
    promise->reactions.clear();
    for (auto& r : reactions)
        scheduleReaction(realm, promise, std::move(r));
    if (state == PromiseObject::State::Rejected && !promise->handled)
        realm.pendingRejections.push_back(promise);
}

void addReaction(Realm& realm, PromiseObject* promise, PromiseObject::Reaction reaction)
{
    promise->handled = true;
    if (promise->state == PromiseObject::State::Pending)
        promise->reactions.push_back(std::move(reaction));
    else
        scheduleReaction(realm, promise, std::move(reaction));
}

// resolve and reject functions handed to an executor or a thenable.
std::pair<Function*, Function*> resolvingFunctions(Realm& realm, PromiseObject* promise)
{
    auto alreadyResolved = std::make_shared<bool>(false);
    Function* resolve = realm.newFunction("", 1, [promise, alreadyResolved](Realm& r, const Value&, std::span<const Value> args, Object*) {
        if (!*alreadyResolved) {
            *alreadyResolved = true;
            resolvePromise(r, promise, arg(args, 0));
        }
        return Value::undefined();
    });
    Function* reject = realm.newFunction("", 1, [promise, alreadyResolved](Realm& r, const Value&, std::span<const Value> args, Object*) {
        if (!*alreadyResolved) {
            *alreadyResolved = true;
            rejectPromise(r, promise, arg(args, 0));
        }
        return Value::undefined();
    });
    // The functions keep the promise alive.
    resolve->internal = Value::object(promise);
    reject->internal = Value::object(promise);
    return { resolve, reject };
}

} // namespace

void rejectPromise(Realm& realm, PromiseObject* promise, const Value& reason) { settle(realm, promise, PromiseObject::State::Rejected, reason); }

void resolvePromise(Realm& realm, PromiseObject* promise, const Value& value)
{
    if (promise->state != PromiseObject::State::Pending)
        return;
    if (value.isObject() && value.asObject() == promise) {
        rejectPromise(realm, promise, Value::object(realm.newError(ErrorType::TypeError, "Chaining cycle detected for promise")));
        return;
    }
    if (value.isObject()) {
        // Our own promises: adopt directly (no extra `then` lookup).
        if (auto* other = dynamic_cast<PromiseObject*>(value.asObject())) {
            PromiseObject::Reaction r;
            r.native = [promise](Realm& rr, bool fulfilled, const Value& v) {
                if (fulfilled)
                    resolvePromise(rr, promise, v);
                else
                    rejectPromise(rr, promise, v);
            };
            r.keepAlive = Value::object(promise);
            addReaction(realm, other, std::move(r));
            return;
        }
        Value then;
        try {
            then = realm.get(value, "then");
        } catch (ThrowException& e) {
            rejectPromise(realm, promise, e.value);
            return;
        }
        if (realm.isCallable(then)) {
            auto [resolve, reject] = resolvingFunctions(realm, promise);
            realm.enqueueMicrotask(
                [&realm, value, then, resolve = resolve, reject = reject] {
                    try {
                        Value args[] = { Value::object(resolve), Value::object(reject) };
                        realm.call(then, value, args);
                    } catch (ThrowException& e) {
                        Value args[] = { e.value };
                        realm.call(Value::object(reject), Value::undefined(), args);
                    }
                },
                { value, then, Value::object(resolve), Value::object(reject) });
            return;
        }
    }
    settle(realm, promise, PromiseObject::State::Fulfilled, value);
}

PromiseObject* toPromise(Realm& realm, const Value& value)
{
    if (value.isObject()) {
        if (auto* p = dynamic_cast<PromiseObject*>(value.asObject()))
            return p;
    }
    PromiseObject* p = newPromise(realm);
    resolvePromise(realm, p, value);
    return p;
}

void whenSettled(Realm& realm, PromiseObject* promise, std::function<void(Realm&, bool, const Value&)> callback, Value keepAlive)
{
    PromiseObject::Reaction r;
    r.native = std::move(callback);
    r.keepAlive = std::move(keepAlive);
    addReaction(realm, promise, std::move(r));
}

// ---------------------------------------------------------------------------
// Coroutines and generators
// ---------------------------------------------------------------------------

CoroutineObject::CoroutineObject(Realm& realm, std::function<Value()> body)
    : Object(Class::Object, nullptr), m_realm(realm), m_fiber([this, body = std::move(body)] {
          try {
              value = body();
          } catch (ThrowException& e) {
              threw = true;
              value = e.value;
          } catch (GeneratorReturn& r) {
              value = r.value;
          } catch (CoroutineCancelled&) {
          }
          done = true;
      }),
      m_depth(realm.callDepth)
{
}

CoroutineObject::~CoroutineObject()
{
    // A coroutine that can never resume: unwind its stack so its C++
    // objects are destroyed properly.
    if (m_fiber.started() && !m_fiber.finished() && !m_fiber.running()) {
        try {
            resume(Value::undefined(), Mode::Cancel);
        } catch (...) {
        }
    }
}

void CoroutineObject::trace(std::vector<Object*>& out) const
{
    push(out, value);
    push(out, m_sent);
    for (const Value& v : keep)
        push(out, v);
    if (promise)
        out.push_back(promise);
    m_fiber.forEachRoot([&](const void* from, const void* to) { scanMemory(from, to, out); });
}

void CoroutineObject::resume(const Value& sent, Mode mode)
{
    if (done || m_fiber.running())
        return;
    m_sent = sent;
    m_mode = mode;
    CoroutineObject* previous = m_realm.currentCoroutine;
    int outerDepth = m_realm.callDepth;
    m_realm.currentCoroutine = this;
    m_realm.callDepth = m_depth;
    struct Restore {
        Realm& r;
        CoroutineObject* previous;
        int outerDepth;
        CoroutineObject* self;
        ~Restore()
        {
            self->m_depth = r.callDepth;
            r.callDepth = outerDepth;
            r.currentCoroutine = previous;
        }
    } restore { m_realm, previous, outerDepth, this };
    m_fiber.resume();
}

Value CoroutineObject::suspend(const Value& out)
{
    value = out;
    m_fiber.suspend();
    switch (m_mode) {
    case Mode::Next:
        return m_sent;
    case Mode::Throw:
        throw ThrowException { m_sent };
    case Mode::Return:
        throw GeneratorReturn { m_sent };
    case Mode::Cancel:
        throw CoroutineCancelled {};
    }
    return m_sent;
}

void CoroutineObject::settle()
{
    if (!done || !promise)
        return;
    if (threw)
        rejectPromise(m_realm, promise, value);
    else
        resolvePromise(m_realm, promise, value);
}

void GeneratorObject::trace(std::vector<Object*>& out) const
{
    Object::trace(out);
    if (coroutine)
        out.push_back(coroutine);
}

namespace builtins {

void installPromises(Realm& realm)
{
    Object* proto = realm.promisePrototype;
    Function* ctor = defineConstructor(realm, "Promise", 1, proto, [](Realm& r, const Value&, std::span<const Value> args, Object* newTarget) {
        if (!newTarget)
            r.throwError(ErrorType::TypeError, "Promise constructor cannot be invoked without 'new'");
        Value executor = arg(args, 0);
        if (!r.isCallable(executor))
            r.throwError(ErrorType::TypeError, "Promise resolver " + r.describe(executor) + " is not a function");
        Value p = r.get(Value::object(newTarget), "prototype");
        PromiseObject* promise = newPromise(r, p.isObject() ? p.asObject() : nullptr);
        auto [resolve, reject] = resolvingFunctions(r, promise);
        try {
            Value cargs[] = { Value::object(resolve), Value::object(reject) };
            r.call(executor, Value::undefined(), cargs);
        } catch (ThrowException& e) {
            Value cargs[] = { e.value };
            r.call(Value::object(reject), Value::undefined(), cargs);
        }
        return Value::object(promise);
    });
    auto thisPromise = [](Realm& r, const Value& self) {
        auto* p = self.isObject() ? dynamic_cast<PromiseObject*>(self.asObject()) : nullptr;
        if (!p)
            r.throwError(ErrorType::TypeError, "Method Promise.prototype.then called on incompatible receiver");
        return p;
    };
    realm.method(proto, "then", 2, [thisPromise](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        PromiseObject* p = thisPromise(r, self);
        PromiseObject* derived = newPromise(r);
        PromiseObject::Reaction reaction;
        reaction.onFulfilled = arg(args, 0);
        reaction.onRejected = arg(args, 1);
        reaction.derived = derived;
        addReaction(r, p, std::move(reaction));
        return Value::object(derived);
    });
    realm.method(proto, "catch", 1, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        Value cargs[] = { Value::undefined(), arg(args, 0) };
        return r.call(r.get(self, "then"), self, cargs);
    });
    realm.method(proto, "finally", 1, [](Realm& r, const Value& self, std::span<const Value> args, Object*) {
        Value onFinally = arg(args, 0);
        if (!r.isCallable(onFinally)) {
            Value cargs[] = { onFinally, onFinally };
            return r.call(r.get(self, "then"), self, cargs);
        }
        // Run the callback, then pass the original outcome through.
        Function* onFulfilled = r.newFunction("", 1, [onFinally](Realm& rr, const Value&, std::span<const Value> a, Object*) {
            Value result = rr.call(onFinally, Value::undefined());
            PromiseObject* wait = toPromise(rr, result);
            PromiseObject* out = newPromise(rr);
            Value v = arg(a, 0);
            whenSettled(rr, wait, [out, v](Realm& r3, bool ok, const Value& reason) {
                if (ok)
                    resolvePromise(r3, out, v);
                else
                    rejectPromise(r3, out, reason);
            }, Value::object(out));
            return Value::object(out);
        });
        Function* onRejected = r.newFunction("", 1, [onFinally](Realm& rr, const Value&, std::span<const Value> a, Object*) {
            Value result = rr.call(onFinally, Value::undefined());
            PromiseObject* wait = toPromise(rr, result);
            PromiseObject* out = newPromise(rr);
            Value reason = arg(a, 0);
            whenSettled(rr, wait, [out, reason](Realm& r3, bool ok, const Value& other) { rejectPromise(r3, out, ok ? reason : other); }, Value::object(out));
            return Value::object(out);
        });
        onFulfilled->internal = onFinally;
        onRejected->internal = onFinally;
        Value cargs[] = { Value::object(onFulfilled), Value::object(onRejected) };
        return r.call(r.get(self, "then"), self, cargs);
    });
    realm.defineValue(proto, realm.symbolToStringTag, Value::string("Promise"));

    realm.method(ctor, "resolve", 1, [](Realm& r, const Value&, std::span<const Value> args, Object*) { return Value::object(toPromise(r, arg(args, 0))); });
    realm.method(ctor, "reject", 1, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        PromiseObject* p = newPromise(r);
        rejectPromise(r, p, arg(args, 0));
        return Value::object(p);
    });
    // all / allSettled / any / race share the bookkeeping.
    enum class Combinator { All, AllSettled, Any, Race };
    auto combinator = [](Combinator kind) {
        return [kind](Realm& r, const Value&, std::span<const Value> args, Object*) {
            PromiseObject* result = newPromise(r);
            std::vector<Value> items;
            r.iterate(arg(args, 0), [&](const Value& v) {
                items.push_back(v);
                return true;
            });
            struct State {
                std::vector<Value> values;
                size_t remaining;
            };
            auto state = std::make_shared<State>();
            state->values.resize(items.size());
            state->remaining = items.size();
            // The values array lives on a JS object so the collector sees it.
            Object* holder = r.newArray();
            auto finishAll = [state, result, holder, kind](Realm& rr) {
                holder->elements = state->values;
                if (kind == Combinator::Any) {
                    Object* error = rr.newError(ErrorType::Error, "All promises were rejected");
                    rr.defineValue(error, "name", Value::string("AggregateError"));
                    rr.defineValue(error, "errors", Value::object(rr.newArray(state->values)));
                    rejectPromise(rr, result, Value::object(error));
                } else {
                    resolvePromise(rr, result, Value::object(rr.newArray(state->values)));
                }
            };
            if (items.empty()) {
                if (kind != Combinator::Race)
                    finishAll(r);
                return Value::object(result);
            }
            for (size_t i = 0; i < items.size(); ++i) {
                PromiseObject* p = toPromise(r, items[i]);
                whenSettled(r, p, [state, result, holder, kind, i, finishAll](Realm& rr, bool ok, const Value& v) {
                    if (result->state != PromiseObject::State::Pending)
                        return;
                    switch (kind) {
                    case Combinator::Race:
                        if (ok)
                            resolvePromise(rr, result, v);
                        else
                            rejectPromise(rr, result, v);
                        return;
                    case Combinator::All:
                        if (!ok) {
                            rejectPromise(rr, result, v);
                            return;
                        }
                        state->values[i] = v;
                        break;
                    case Combinator::Any:
                        if (ok) {
                            resolvePromise(rr, result, v);
                            return;
                        }
                        state->values[i] = v;
                        break;
                    case Combinator::AllSettled: {
                        Object* entry = rr.newObject();
                        rr.defineValue(entry, "status", Value::string(ok ? "fulfilled" : "rejected"), true);
                        rr.defineValue(entry, ok ? "value" : "reason", v, true);
                        state->values[i] = Value::object(entry);
                        break;
                    }
                    }
                    holder->elements = state->values;
                    if (--state->remaining == 0)
                        finishAll(rr);
                }, Value::object(holder));
            }
            (void)result;
            return Value::object(result);
        };
    };
    realm.method(ctor, "all", 1, combinator(Combinator::All));
    realm.method(ctor, "allSettled", 1, combinator(Combinator::AllSettled));
    realm.method(ctor, "any", 1, combinator(Combinator::Any));
    realm.method(ctor, "race", 1, combinator(Combinator::Race));
    realm.method(ctor, "withResolvers", 0, [](Realm& r, const Value&, std::span<const Value>, Object*) {
        PromiseObject* p = newPromise(r);
        auto [resolve, reject] = resolvingFunctions(r, p);
        Object* out = r.newObject();
        r.defineValue(out, "promise", Value::object(p), true);
        r.defineValue(out, "resolve", Value::object(resolve), true);
        r.defineValue(out, "reject", Value::object(reject), true);
        return Value::object(out);
    });

    realm.method(realm.global, "queueMicrotask", 1, [](Realm& r, const Value&, std::span<const Value> args, Object*) {
        Value fn = arg(args, 0);
        if (!r.isCallable(fn))
            r.throwError(ErrorType::TypeError, "queueMicrotask needs a function");
        r.enqueueMicrotask([&r, fn] { r.call(fn, Value::undefined()); }, { fn });
        return Value::undefined();
    });

    // --- Generators ---
    Object* gp = realm.generatorPrototype;
    auto resumeGenerator = [](CoroutineObject::Mode mode) {
        return [mode](Realm& r, const Value& self, std::span<const Value> args, Object*) {
            auto* g = self.isObject() ? dynamic_cast<GeneratorObject*>(self.asObject()) : nullptr;
            if (!g || !g->coroutine)
                r.throwError(ErrorType::TypeError, "next method called on incompatible receiver");
            CoroutineObject* co = g->coroutine;
            if (co->running())
                r.throwError(ErrorType::TypeError, "Generator is already running");
            Value sent = arg(args, 0);
            if (!co->started() && mode != CoroutineObject::Mode::Next) {
                co->done = true; // finished before it began
            }
            if (co->done) {
                if (mode == CoroutineObject::Mode::Throw)
                    throw ThrowException { sent };
                return builtins::iteratorResult(r, mode == CoroutineObject::Mode::Return ? sent : Value::undefined(), true);
            }
            co->resume(sent, mode);
            if (co->threw) {
                co->threw = false;
                Value error = co->value;
                co->value = Value::undefined();
                throw ThrowException { error };
            }
            Value v = co->value;
            if (co->done)
                co->value = Value::undefined();
            return builtins::iteratorResult(r, v, co->done);
        };
    };
    realm.method(gp, "next", 1, resumeGenerator(CoroutineObject::Mode::Next));
    realm.method(gp, "return", 1, resumeGenerator(CoroutineObject::Mode::Return));
    realm.method(gp, "throw", 1, resumeGenerator(CoroutineObject::Mode::Throw));
    realm.defineValue(gp, realm.symbolToStringTag, Value::string("Generator"));
}

} // namespace builtins

} // namespace talon::js
