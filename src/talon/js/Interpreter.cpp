// The tree-walking interpreter: Realm's core operations (property access,
// conversions, calls) and the evaluation of statements and expressions.

#include <algorithm>
#include <cmath>
#include <unordered_set>

#include "talon/js/Parser.h"
#include "talon/js/Promise.h"
#include "talon/js/Realm.h"

namespace talon::js {

namespace {

constexpr int kMaxCallDepth = 350;

enum class CompletionType { Normal, Return, Break, Continue };

struct Completion {
    CompletionType type = CompletionType::Normal;
    Value value;
    const std::string* label = nullptr;
    bool hasValue = false; // the statement produced a value (for eval and the console)
};

// `a?.b.c` with a nullish: the whole chain is undefined.
struct ShortCircuit {};

std::string keyFromNode(const Node* key)
{
    return key->kind == NodeKind::Number ? numberToString(key->number) : key->text;
}

class Interpreter {
public:
    Interpreter(Realm& realm, std::shared_ptr<const Program> program) : m_realm(realm), m_program(std::move(program)) {}

    Completion execStatements(const std::vector<Node*>& statements, Environment* env);
    Value eval(const Node* n, Environment* env);
    void hoist(const std::vector<Node*>& statements, Environment* varEnv, Environment* lexEnv, bool topLevel);
    void bindPattern(const Node* pattern, const Value& value, Environment* env, int mode);
    Function* makeFunction(const Node* node, Environment* scope, const std::string& name, Object* homeObject = nullptr);
    void initializeFields(Function* constructor, const Value& instance);

    // Binding modes for patterns.
    static constexpr int kAssign = 0, kVar = 1, kLet = 2, kConst = 3;

private:
    Completion exec(const Node* n, Environment* env, const std::string* label = nullptr);
    Completion execBlock(const std::vector<Node*>& statements, Environment* env);
    Completion execFor(const Node* n, Environment* env, const std::string* label);
    Completion execForInOf(const Node* n, Environment* env, const std::string* label);
    Completion execTry(const Node* n, Environment* env);
    Completion execSwitch(const Node* n, Environment* env);
    bool loopShouldStop(Completion& c, const std::string* label, Completion& result);

    Value lookup(const std::string& name, Environment* env, bool forTypeof = false);
    void assignName(const std::string& name, const Value& value, Environment* env);
    void declare(const std::string& name, const Value& value, Environment* env, int mode);
    Environment* thisScope(Environment* env);
    Value thisValue(Environment* env);

    Value evalBinary(const std::string& op, const Value& a, const Value& b);
    Value evalAssign(const Node* n, Environment* env);
    Value evalUpdate(const Node* n, Environment* env);
    Value evalCall(const Node* n, Environment* env);
    Value evalNew(const Node* n, Environment* env);
    Value evalMember(const Node* n, Environment* env, Value* baseOut = nullptr);
    Value evalObject(const Node* n, Environment* env);
    Value evalArray(const Node* n, Environment* env);
    Value evalClass(const Node* n, Environment* env);
    Value evalTemplate(const Node* n, Environment* env);
    Value evalTagged(const Node* n, Environment* env);
    Value evalUnary(const Node* n, Environment* env);
    void evalArguments(const std::vector<Node*>& args, Environment* env, std::vector<Value>& out);
    Value evalAwait(const Node* n, Environment* env);
    Value evalYield(const Node* n, Environment* env);
    std::string memberKey(const Node* n, Environment* env);
    Value superBase(Environment* env);

    Realm& m_realm;
    std::shared_ptr<const Program> m_program;
};

// ---------------------------------------------------------------------------
// Scopes and declarations
// ---------------------------------------------------------------------------

// var names in a statement list, without entering functions.
void collectVarNames(const Node* n, std::vector<const Node*>& out)
{
    if (!n)
        return;
    switch (n->kind) {
    case NodeKind::VarDecl:
        if (n->text == "var") {
            for (const Node* d : n->list)
                out.push_back(d->a);
        }
        return;
    case NodeKind::Block:
    case NodeKind::Program:
        for (const Node* s : n->list)
            collectVarNames(s, out);
        return;
    case NodeKind::If:
        collectVarNames(n->b, out);
        collectVarNames(n->c, out);
        return;
    case NodeKind::For:
        collectVarNames(n->a, out);
        collectVarNames(n->d, out);
        return;
    case NodeKind::ForIn:
    case NodeKind::ForOf:
        collectVarNames(n->a, out);
        collectVarNames(n->d, out);
        return;
    case NodeKind::While:
    case NodeKind::DoWhile:
        collectVarNames(n->d, out);
        return;
    case NodeKind::Labeled:
        collectVarNames(n->a, out);
        return;
    case NodeKind::Try:
        collectVarNames(n->a, out);
        collectVarNames(n->c, out);
        collectVarNames(n->d, out);
        return;
    case NodeKind::Switch:
        for (const Node* c : n->list) {
            for (const Node* s : c->list)
                collectVarNames(s, out);
        }
        return;
    default:
        return;
    }
}

void patternNames(const Node* p, std::vector<std::string>& out)
{
    if (!p)
        return;
    switch (p->kind) {
    case NodeKind::Identifier:
        out.push_back(p->text);
        break;
    case NodeKind::AssignPattern:
    case NodeKind::Rest:
        patternNames(p->a, out);
        break;
    case NodeKind::ArrayPattern:
        for (const Node* e : p->list)
            patternNames(e, out);
        break;
    case NodeKind::ObjectPattern:
        for (const Node* e : p->list)
            patternNames(e->kind == NodeKind::Rest ? e->a : e->b, out);
        break;
    default:
        break;
    }
}

bool needsScope(const std::vector<Node*>& statements)
{
    for (const Node* s : statements) {
        if ((s->kind == NodeKind::VarDecl && s->text != "var") || s->kind == NodeKind::ClassDecl || s->kind == NodeKind::FunctionDecl)
            return true;
    }
    return false;
}

void Interpreter::declare(const std::string& name, const Value& value, Environment* env, int mode)
{
    if (mode == kAssign) {
        assignName(name, value, env);
        return;
    }
    if (mode == kVar) {
        // var: the nearest function scope (or the global object).
        Environment* e = env;
        while (e && !e->functionScope && e->parent && e != m_realm.globalScope)
            e = e->parent;
        if (e == m_realm.globalScope || !e) {
            m_realm.set(Value::object(m_realm.global), name, value);
            return;
        }
        if (auto* b = e->lookupHere(name))
            b->value = value;
        else
            e->bindings[name] = { value, false };
        return;
    }
    env->bindings[name] = { value, mode == kConst };
}

void Interpreter::hoist(const std::vector<Node*>& statements, Environment* varEnv, Environment* lexEnv, bool topLevel)
{
    std::vector<const Node*> vars;
    for (const Node* s : statements)
        collectVarNames(s, vars);
    for (const Node* target : vars) {
        std::vector<std::string> names;
        patternNames(target, names);
        for (const std::string& name : names) {
            if (topLevel) {
                if (!m_realm.hasProperty(m_realm.global, name))
                    m_realm.defineValue(m_realm.global, name, Value::undefined(), true);
            } else if (!varEnv->lookupHere(name)) {
                varEnv->bindings[name] = { Value::undefined(), false };
            }
        }
    }
    for (const Node* s : statements) {
        if (s->kind == NodeKind::FunctionDecl) {
            Function* f = makeFunction(s, lexEnv, s->text);
            if (topLevel)
                m_realm.set(Value::object(m_realm.global), s->text, Value::object(f));
            else
                lexEnv->bindings[s->text] = { Value::object(f), false };
        } else if ((s->kind == NodeKind::VarDecl && s->text != "var") || s->kind == NodeKind::ClassDecl) {
            std::vector<std::string> names;
            if (s->kind == NodeKind::ClassDecl)
                names.push_back(s->text);
            else
                for (const Node* d : s->list)
                    patternNames(d->a, names);
            for (const std::string& name : names) {
                if (!lexEnv->lookupHere(name))
                    lexEnv->bindings[name] = { Value::undefined(), false };
            }
        }
    }
}

Value Interpreter::lookup(const std::string& name, Environment* env, bool forTypeof)
{
    for (Environment* e = env; e; e = e->parent) {
        if (auto* b = e->lookupHere(name))
            return b->value;
    }
    if (name == "undefined")
        return Value::undefined();
    if (m_realm.hasProperty(m_realm.global, name))
        return m_realm.getProperty(m_realm.global, name, Value::object(m_realm.global));
    if (forTypeof)
        return Value::undefined();
    m_realm.throwError(ErrorType::ReferenceError, name + " is not defined");
}

void Interpreter::assignName(const std::string& name, const Value& value, Environment* env)
{
    for (Environment* e = env; e; e = e->parent) {
        if (auto* b = e->lookupHere(name)) {
            if (b->constant)
                m_realm.throwError(ErrorType::TypeError, "Assignment to constant variable '" + name + "'");
            b->value = value;
            return;
        }
    }
    m_realm.set(Value::object(m_realm.global), name, value);
}

Environment* Interpreter::thisScope(Environment* env)
{
    for (Environment* e = env; e; e = e->parent) {
        if (e->hasThis)
            return e;
    }
    return nullptr;
}

Value Interpreter::thisValue(Environment* env)
{
    Environment* scope = thisScope(env);
    if (!scope)
        return Value::object(m_realm.global);
    if (scope->function && scope->function->derived && scope->thisValue.isUndefined())
        m_realm.throwError(ErrorType::ReferenceError, "Must call super constructor before accessing 'this'");
    return scope->thisValue;
}

// ---------------------------------------------------------------------------
// Functions
// ---------------------------------------------------------------------------

Function* Interpreter::makeFunction(const Node* node, Environment* scope, const std::string& name, Object* homeObject)
{
    Function* f = m_realm.make<Function>(m_realm.functionPrototype);
    f->node = node;
    f->program = m_program;
    f->scope = scope;
    f->arrow = node->kind == NodeKind::Arrow;
    f->strict = node->strict;
    f->homeObject = homeObject;
    int length = 0;
    for (const Node* p : node->list) {
        if (p->kind == NodeKind::AssignPattern || p->kind == NodeKind::Rest)
            break;
        ++length;
    }
    m_realm.defineValue(f, "length", Value::number(length));
    m_realm.defineValue(f, "name", Value::string(name));
    bool isAsync = node->flag2, generator = node->kind != NodeKind::Arrow && node->flag;
    if (generator) {
        // Generator objects inherit from the function's prototype.
        Object* prototype = m_realm.make<Object>(Class::Object, m_realm.generatorPrototype);
        Property p;
        p.value = Value::object(prototype);
        p.enumerable = false;
        f->properties.set("prototype", p);
    }
    // Plain functions (not arrows, methods, async or generators) can be constructors.
    if (!f->arrow && !homeObject && !isAsync && !generator) {
        f->constructor = true;
        Object* prototype = m_realm.newObject();
        m_realm.defineValue(prototype, "constructor", Value::object(f));
        Property p;
        p.value = Value::object(prototype);
        p.enumerable = false;
        p.configurable = false;
        f->properties.set("prototype", p);
    }
    return f;
}

void Interpreter::initializeFields(Function* constructor, const Value& instance)
{
    for (const auto& [key, init] : constructor->fields) {
        Value v;
        if (init) {
            Environment* env = m_realm.make<Environment>(constructor->scope);
            env->hasThis = true;
            env->thisValue = instance;
            env->function = constructor;
            v = eval(init, env);
        }
        if (instance.isObject()) {
            Property p;
            p.value = v;
            instance.asObject()->properties.set(key, p);
        }
    }
}

// Calls a function. `finalThis` receives `this` at the end (constructors).
Value callFunction(Realm& realm, Function* f, const Value& thisArg, std::span<const Value> args, Object* newTarget, Value* finalThis)
{
    if (f->boundTarget) {
        std::vector<Value> all = f->boundArgs;
        all.insert(all.end(), args.begin(), args.end());
        if (newTarget)
            return realm.construct(Value::object(f->boundTarget), all, newTarget == f ? f->boundTarget : newTarget);
        return realm.call(Value::object(f->boundTarget), f->boundThis, all);
    }
    if (f->native)
        return f->native(realm, thisArg, args, newTarget);
    if (f->classConstructor && !newTarget)
        realm.throwError(ErrorType::TypeError, "Class constructor " + realm.toString(realm.get(Value::object(f), "name")) + " cannot be invoked without 'new'");
    if (realm.callDepth >= kMaxCallDepth)
        realm.throwError(ErrorType::RangeError, "Maximum call stack size exceeded");
    if (realm.currentCoroutine) { // coroutine stacks are smaller: check the room left
        char probe;
        if (&probe < realm.currentCoroutine->stackLimit())
            realm.throwError(ErrorType::RangeError, "Maximum call stack size exceeded");
    }
    realm.checkInterrupt();

    const Node* fnNode = f->node;
    bool isAsync = fnNode && fnNode->flag2 && (fnNode->kind == NodeKind::Function || fnNode->kind == NodeKind::FunctionDecl || fnNode->kind == NodeKind::Arrow);
    bool isGenerator = fnNode && fnNode->kind != NodeKind::Arrow && fnNode->flag;
    if ((isAsync || isGenerator) && !finalThis) {
        if (isAsync && isGenerator)
            realm.throwError(ErrorType::SyntaxError, "async generators are not supported yet");
        std::vector<Value> argsCopy(args.begin(), args.end());
        Value self = thisArg;
        Object* target = newTarget;
        auto* co = realm.make<CoroutineObject>(realm, [&realm, f, self, argsCopy, target]() {
            Value unusedThis;
            return callFunction(realm, f, self, argsCopy, target, &unusedThis);
        });
        co->keep = argsCopy;
        co->keep.push_back(self);
        co->keep.push_back(Value::object(f));
        if (isAsync) {
            co->isAsync = true;
            co->promise = newPromise(realm);
            co->resume(Value::undefined(), CoroutineObject::Mode::Next);
            co->settle();
            return Value::object(co->promise);
        }
        Value proto = realm.get(Value::object(f), "prototype");
        auto* generator = realm.make<GeneratorObject>(proto.isObject() ? proto.asObject() : realm.generatorPrototype);
        generator->coroutine = co;
        return Value::object(generator);
    }

    struct Depth {
        Realm& r;
        explicit Depth(Realm& realm) : r(realm) { ++r.callDepth; }
        ~Depth() { --r.callDepth; }
    } depth(realm);

    Interpreter interpreter(realm, f->program);
    Environment* env = realm.make<Environment>(f->scope);
    env->functionScope = true;
    if (!f->arrow) {
        env->hasThis = true;
        env->function = f;
        env->newTarget = newTarget;
        if (f->derived && newTarget)
            env->thisValue = Value::undefined(); // set by super()
        else if (thisArg.isNullish() && !f->strict && !f->classConstructor)
            env->thisValue = Value::object(realm.global);
        else
            env->thisValue = thisArg;
    }

    if (f->defaultConstructor) {
        if (f->derived) {
            Value instance = realm.construct(Value::object(f->proto), args, newTarget);
            env->thisValue = instance;
        }
        interpreter.initializeFields(f, env->thisValue);
        if (finalThis)
            *finalThis = env->thisValue;
        return Value::undefined();
    }

    const Node* node = f->node;
    if (node->usesArguments && !f->arrow) {
        Object* arguments = realm.make<Object>(Class::Arguments, realm.objectPrototype);
        arguments->elements.assign(args.begin(), args.end());
        env->bindings["arguments"] = { Value::object(arguments), false };
    }
    for (size_t i = 0; i < node->list.size(); ++i) {
        const Node* param = node->list[i];
        if (param->kind == NodeKind::Rest) {
            std::vector<Value> rest;
            if (i < args.size())
                rest.assign(args.begin() + static_cast<std::ptrdiff_t>(i), args.end());
            interpreter.bindPattern(param->a, Value::object(realm.newArray(std::move(rest))), env, Interpreter::kLet);
            break;
        }
        interpreter.bindPattern(param, i < args.size() ? args[i] : Value::undefined(), env, Interpreter::kLet);
    }
    if (f->classConstructor && !f->derived)
        interpreter.initializeFields(f, env->thisValue);

    Value result;
    if (f->arrow && node->flag) { // expression body
        result = interpreter.eval(node->a, env);
    } else {
        const Node* body = node->a;
        interpreter.hoist(body->list, env, env, false);
        Completion c = interpreter.execStatements(body->list, env);
        if (c.type == CompletionType::Return)
            result = c.value;
    }
    if (finalThis)
        *finalThis = env->thisValue;
    return result;
}

// ---------------------------------------------------------------------------
// Patterns
// ---------------------------------------------------------------------------

void Interpreter::bindPattern(const Node* pattern, const Value& value, Environment* env, int mode)
{
    switch (pattern->kind) {
    case NodeKind::Identifier:
        declare(pattern->text, value, env, mode);
        return;
    case NodeKind::Member: {
        Value base = eval(pattern->a, env);
        m_realm.set(base, memberKey(pattern, env), value);
        return;
    }
    case NodeKind::AssignPattern: {
        Value v = value;
        if (v.isUndefined()) {
            v = eval(pattern->b, env);
            // Anonymous functions take the binding's name.
            if (pattern->a->kind == NodeKind::Identifier && v.isObject() && v.asObject()->isCallable()
                && (pattern->b->kind == NodeKind::Function || pattern->b->kind == NodeKind::Arrow) && pattern->b->text.empty())
                m_realm.defineValue(v.asObject(), "name", Value::string(pattern->a->text));
        }
        bindPattern(pattern->a, v, env, mode);
        return;
    }
    case NodeKind::ArrayPattern: {
        if (value.isNullish())
            m_realm.throwError(ErrorType::TypeError, m_realm.describe(value) + " is not iterable");
        RootedValues rooted(m_realm);
        std::vector<Value>& items = rooted.values;
        size_t needed = pattern->list.size();
        bool hasRest = !pattern->list.empty() && pattern->list.back()->kind == NodeKind::Rest;
        m_realm.iterate(value, [&](const Value& v) {
            items.push_back(v);
            return hasRest || items.size() < needed;
        });
        for (size_t i = 0; i < pattern->list.size(); ++i) {
            const Node* element = pattern->list[i];
            if (element->kind == NodeKind::Hole)
                continue;
            if (element->kind == NodeKind::Rest) {
                std::vector<Value> rest;
                if (i < items.size())
                    rest.assign(items.begin() + static_cast<std::ptrdiff_t>(i), items.end());
                bindPattern(element->a, Value::object(m_realm.newArray(std::move(rest))), env, mode);
                break;
            }
            bindPattern(element, i < items.size() ? items[i] : Value::undefined(), env, mode);
        }
        return;
    }
    case NodeKind::ObjectPattern: {
        if (value.isNullish())
            m_realm.throwError(ErrorType::TypeError, "Cannot destructure " + m_realm.describe(value));
        std::unordered_set<std::string> used;
        for (const Node* prop : pattern->list) {
            if (prop->kind == NodeKind::Rest) {
                Object* rest = m_realm.newObject();
                if (value.isObject()) {
                    for (const std::string& key : m_realm.ownKeys(value.asObject())) {
                        if (!used.contains(key))
                            m_realm.set(Value::object(rest), key, m_realm.get(value, key));
                    }
                }
                bindPattern(prop->a, Value::object(rest), env, mode);
                continue;
            }
            std::string key = prop->flag ? m_realm.toPropertyKey(eval(prop->a, env)) : keyFromNode(prop->a);
            used.insert(key);
            bindPattern(prop->b, m_realm.get(value, key), env, mode);
        }
        return;
    }
    default:
        m_realm.throwError(ErrorType::SyntaxError, "invalid destructuring target");
    }
}

// ---------------------------------------------------------------------------
// Statements
// ---------------------------------------------------------------------------

// The value of a statement list is the last value a statement in it produced.
Completion Interpreter::execStatements(const std::vector<Node*>& statements, Environment* env)
{
    Completion result;
    for (const Node* s : statements) {
        Completion c = exec(s, env);
        if (c.hasValue) {
            result.value = c.value;
            result.hasValue = true;
        }
        if (c.type != CompletionType::Normal) {
            if (!c.hasValue && result.hasValue) {
                c.value = result.value;
                c.hasValue = true;
            }
            return c;
        }
    }
    return result;
}

Completion Interpreter::execBlock(const std::vector<Node*>& statements, Environment* env)
{
    if (needsScope(statements)) {
        Environment* blockEnv = m_realm.make<Environment>(env);
        hoist(statements, env, blockEnv, false);
        return execStatements(statements, blockEnv);
    }
    return execStatements(statements, env);
}

bool Interpreter::loopShouldStop(Completion& c, const std::string* label, Completion& result)
{
    switch (c.type) {
    case CompletionType::Normal:
        return false;
    case CompletionType::Continue:
        if (!c.label || (label && *c.label == *label))
            return false;
        result = c;
        return true;
    case CompletionType::Break:
        if (!c.label || (label && *c.label == *label))
            result = {};
        else
            result = c;
        return true;
    case CompletionType::Return:
        result = c;
        return true;
    }
    return true;
}

Completion Interpreter::exec(const Node* n, Environment* env, const std::string* label)
{
    m_realm.currentLine = n->line;
    switch (n->kind) {
    case NodeKind::ExprStmt: {
        Completion c;
        c.value = eval(n->a, env);
        c.hasValue = true;
        return c;
    }
    case NodeKind::VarDecl: {
        int mode = n->text == "var" ? kVar : n->text == "let" ? kLet : kConst;
        for (const Node* d : n->list) {
            if (!d->b && mode == kVar)
                continue; // `var x;` leaves x alone
            Value v = d->b ? eval(d->b, env) : Value::undefined();
            if (d->b && d->a->kind == NodeKind::Identifier && v.isObject() && v.asObject()->isCallable()
                && (d->b->kind == NodeKind::Function || d->b->kind == NodeKind::Arrow || d->b->kind == NodeKind::Class) && d->b->text.empty())
                m_realm.defineValue(v.asObject(), "name", Value::string(d->a->text));
            if (mode == kVar) {
                bindPattern(d->a, v, env, kAssign);
            } else {
                // let/const: the binding was hoisted into the nearest scope that holds it.
                Environment* target = env;
                std::vector<std::string> names;
                patternNames(d->a, names);
                if (!names.empty()) {
                    for (Environment* e = env; e; e = e->parent) {
                        if (e->lookupHere(names[0])) {
                            target = e;
                            break;
                        }
                    }
                }
                bindPattern(d->a, v, target, mode);
            }
        }
        return {};
    }
    case NodeKind::FunctionDecl:
    case NodeKind::Empty:
    case NodeKind::Debugger:
        return {};
    case NodeKind::ClassDecl: {
        Value cls = evalClass(n, env);
        Environment* target = env;
        for (Environment* e = env; e; e = e->parent) {
            if (e->lookupHere(n->text)) {
                target = e;
                break;
            }
        }
        target->bindings[n->text] = { cls, false };
        return {};
    }
    case NodeKind::Return: {
        Completion c;
        c.type = CompletionType::Return;
        if (n->a)
            c.value = eval(n->a, env);
        c.hasValue = true;
        return c;
    }
    case NodeKind::If:
        if (m_realm.toBoolean(eval(n->a, env)))
            return exec(n->b, env);
        if (n->c)
            return exec(n->c, env);
        return {};
    case NodeKind::Block:
        return execBlock(n->list, env);
    case NodeKind::For:
        return execFor(n, env, label);
    case NodeKind::ForIn:
    case NodeKind::ForOf:
        return execForInOf(n, env, label);
    case NodeKind::While: {
        Completion result;
        while (m_realm.toBoolean(eval(n->a, env))) {
            m_realm.checkInterrupt();
            Completion c = exec(n->d, env);
            if (loopShouldStop(c, label, result))
                return result;
        }
        return {};
    }
    case NodeKind::DoWhile: {
        Completion result;
        do {
            m_realm.checkInterrupt();
            Completion c = exec(n->d, env);
            if (loopShouldStop(c, label, result))
                return result;
        } while (m_realm.toBoolean(eval(n->a, env)));
        return {};
    }
    case NodeKind::Break:
    case NodeKind::Continue: {
        Completion c;
        c.type = n->kind == NodeKind::Break ? CompletionType::Break : CompletionType::Continue;
        if (!n->text.empty())
            c.label = &n->text;
        return c;
    }
    case NodeKind::Throw:
        throw ThrowException { eval(n->a, env) };
    case NodeKind::Try:
        return execTry(n, env);
    case NodeKind::Switch:
        return execSwitch(n, env);
    case NodeKind::Labeled: {
        Completion c = exec(n->a, env, &n->text);
        if (c.type == CompletionType::Break && c.label && *c.label == n->text)
            return {};
        return c;
    }
    default:
        eval(n, env);
        return {};
    }
}

Completion Interpreter::execFor(const Node* n, Environment* env, const std::string* label)
{
    Environment* loopEnv = env;
    std::vector<std::string> perIteration; // let bindings copied for each iteration (closures see their own)
    if (n->a && n->a->kind == NodeKind::VarDecl && n->a->text != "var") {
        loopEnv = m_realm.make<Environment>(env);
        for (const Node* d : n->a->list)
            patternNames(d->a, perIteration);
        for (const std::string& name : perIteration)
            loopEnv->bindings[name] = { Value::undefined(), false };
    }
    if (n->a) {
        if (n->a->kind == NodeKind::VarDecl)
            exec(n->a, loopEnv);
        else
            eval(n->a, loopEnv);
    }
    // `let` loops get a fresh copy of their variables for each iteration, made
    // before the update, so closures in the body keep that iteration's values.
    bool copyEachIteration = !perIteration.empty() && n->a->text == "let";
    auto freshCopy = [&] {
        Environment* next = m_realm.make<Environment>(env);
        next->bindings = loopEnv->bindings;
        loopEnv = next;
    };
    if (copyEachIteration)
        freshCopy();
    Completion result;
    for (;;) {
        m_realm.checkInterrupt();
        if (n->b && !m_realm.toBoolean(eval(n->b, loopEnv)))
            break;
        Completion c = exec(n->d, loopEnv);
        if (loopShouldStop(c, label, result))
            return result;
        if (copyEachIteration)
            freshCopy();
        if (n->c)
            eval(n->c, loopEnv);
    }
    return {};
}

Completion Interpreter::execForInOf(const Node* n, Environment* env, const std::string* label)
{
    Value subject = eval(n->b, env);
    const Node* left = n->a;
    int mode = kAssign;
    const Node* target = left;
    if (left->kind == NodeKind::VarDecl) {
        mode = left->text == "var" ? kVar : left->text == "let" ? kLet : kConst;
        target = left->list[0]->a;
    }
    Completion result;
    bool stopped = false;
    auto body = [&](const Value& v) {
        m_realm.checkInterrupt();
        Environment* iterEnv = mode == kLet || mode == kConst ? m_realm.make<Environment>(env) : env;
        bindPattern(target, v, iterEnv, mode == kVar ? kVar : mode);
        Completion c = exec(n->d, iterEnv);
        if (loopShouldStop(c, label, result)) {
            stopped = true;
            return false;
        }
        return true;
    };
    if (n->kind == NodeKind::ForOf) {
        m_realm.iterate(subject, body);
    } else {
        if (subject.isNullish())
            return {};
        Object* o = m_realm.toObject(subject);
        std::unordered_set<std::string> seen;
        std::vector<std::string> keys;
        for (Object* p = o; p; p = p->proto) {
            for (const std::string& key : m_realm.ownKeys(p, true)) {
                if (!seen.insert(key).second)
                    continue;
                const Property* prop = p->properties.find(key);
                bool enumerable = !prop || prop->enumerable;
                if (enumerable)
                    keys.push_back(key);
            }
        }
        for (const std::string& key : keys) {
            if (!m_realm.hasProperty(o, key))
                continue; // deleted during the loop
            if (!body(Value::string(key)))
                break;
        }
    }
    (void)stopped;
    return result;
}

Completion Interpreter::execTry(const Node* n, Environment* env)
{
    Completion result;
    try {
        result = execBlock(n->a->list, env);
    } catch (ThrowException& e) {
        if (!n->c) {
            if (n->d) {
                Completion f = execBlock(n->d->list, env);
                if (f.type != CompletionType::Normal)
                    return f;
            }
            throw;
        }
        Environment* catchEnv = m_realm.make<Environment>(env);
        if (n->b)
            bindPattern(n->b, e.value, catchEnv, kLet);
        try {
            result = execBlock(n->c->list, catchEnv);
        } catch (ThrowException&) {
            if (n->d) {
                Completion f = execBlock(n->d->list, env);
                if (f.type != CompletionType::Normal)
                    return f;
            }
            throw;
        }
    }
    if (n->d) {
        Completion f = execBlock(n->d->list, env);
        if (f.type != CompletionType::Normal)
            return f;
    }
    return result;
}

Completion Interpreter::execSwitch(const Node* n, Environment* env)
{
    Value subject = eval(n->a, env);
    Environment* switchEnv = m_realm.make<Environment>(env);
    std::vector<Node*> all;
    for (const Node* c : n->list)
        all.insert(all.end(), c->list.begin(), c->list.end());
    hoist(all, env, switchEnv, false);
    int start = -1;
    for (size_t i = 0; i < n->list.size() && start < 0; ++i) {
        const Node* c = n->list[i];
        if (c->a && m_realm.strictEquals(subject, eval(c->a, switchEnv)))
            start = static_cast<int>(i);
    }
    if (start < 0) {
        for (size_t i = 0; i < n->list.size(); ++i) {
            if (!n->list[i]->a)
                start = static_cast<int>(i);
        }
    }
    if (start < 0)
        return {};
    for (size_t i = static_cast<size_t>(start); i < n->list.size(); ++i) {
        Completion c = execStatements(n->list[i]->list, switchEnv);
        if (c.type == CompletionType::Break && !c.label)
            return {};
        if (c.type != CompletionType::Normal)
            return c;
    }
    return {};
}

// ---------------------------------------------------------------------------
// Expressions
// ---------------------------------------------------------------------------

std::string Interpreter::memberKey(const Node* n, Environment* env)
{
    if (!n->flag)
        return n->b->text;
    return m_realm.toPropertyKey(eval(n->b, env));
}

Value Interpreter::superBase(Environment* env)
{
    Environment* scope = thisScope(env);
    Object* home = scope && scope->function ? scope->function->homeObject : nullptr;
    if (!home)
        m_realm.throwError(ErrorType::SyntaxError, "'super' keyword unexpected here");
    return Value::object(home->proto);
}

Value Interpreter::evalMember(const Node* n, Environment* env, Value* baseOut)
{
    if (n->a->kind == NodeKind::Super) {
        Value base = superBase(env);
        std::string key = memberKey(n, env);
        if (baseOut)
            *baseOut = thisValue(env);
        return base.isObject() ? m_realm.getProperty(base.asObject(), key, thisValue(env)) : Value::undefined();
    }
    Value base = eval(n->a, env);
    if (n->flag2 && base.isNullish())
        throw ShortCircuit {};
    std::string key = memberKey(n, env);
    if (baseOut)
        *baseOut = base;
    if (base.isNullish())
        m_realm.throwError(ErrorType::TypeError, "Cannot read properties of " + m_realm.toString(base) + " (reading '" + key + "')");
    return m_realm.get(base, key);
}

void Interpreter::evalArguments(const std::vector<Node*>& args, Environment* env, std::vector<Value>& out)
{
    out.reserve(args.size());
    for (const Node* a : args) {
        if (a->kind == NodeKind::Spread) {
            m_realm.iterate(eval(a->a, env), [&](const Value& v) {
                out.push_back(v);
                return true;
            });
        } else {
            out.push_back(eval(a, env));
        }
    }
}

Value Interpreter::evalCall(const Node* n, Environment* env)
{
    const Node* callee = n->a;
    if (callee->kind == NodeKind::Super) { // super(...)
        Environment* scope = thisScope(env);
        if (!scope || !scope->function)
            m_realm.throwError(ErrorType::SyntaxError, "'super' keyword unexpected here");
        Function* f = scope->function;
        RootedValues args(m_realm);
        evalArguments(n->list, env, args.values);
        Value instance = m_realm.construct(Value::object(f->proto), args.values, scope->newTarget ? scope->newTarget : f);
        scope->thisValue = instance;
        initializeFields(f, instance);
        return Value::undefined();
    }
    Value thisArg;
    Value fn;
    if (callee->kind == NodeKind::Member) {
        fn = evalMember(callee, env, &thisArg);
    } else {
        fn = eval(callee, env);
    }
    if (n->flag2 && fn.isNullish())
        throw ShortCircuit {};
    RootedValues rooted(m_realm);
    rooted.values.push_back(fn);
    rooted.values.push_back(thisArg);
    evalArguments(n->list, env, rooted.values);
    std::span<const Value> args(rooted.values.data() + 2, rooted.values.size() - 2);
    if (!m_realm.isCallable(fn)) {
        std::string what = callee->kind == NodeKind::Identifier ? callee->text : callee->kind == NodeKind::Member && !callee->flag ? callee->b->text : "expression";
        m_realm.throwError(ErrorType::TypeError, what + " is not a function");
    }
    return m_realm.call(fn, thisArg, args);
}

Value Interpreter::evalNew(const Node* n, Environment* env)
{
    RootedValues rooted(m_realm);
    rooted.values.push_back(eval(n->a, env));
    evalArguments(n->list, env, rooted.values);
    Value ctor = rooted.values[0];
    return m_realm.construct(ctor, std::span<const Value>(rooted.values.data() + 1, rooted.values.size() - 1));
}

Value Interpreter::evalArray(const Node* n, Environment* env)
{
    RootedValues rooted(m_realm);
    std::vector<Value>& items = rooted.values;
    items.reserve(n->list.size());
    for (const Node* e : n->list) {
        if (e->kind == NodeKind::Hole) {
            items.push_back(Value::undefined());
        } else if (e->kind == NodeKind::Spread) {
            m_realm.iterate(eval(e->a, env), [&](const Value& v) {
                items.push_back(v);
                return true;
            });
        } else {
            items.push_back(eval(e, env));
        }
    }
    return Value::object(m_realm.newArray(items));
}

Value Interpreter::evalObject(const Node* n, Environment* env)
{
    Object* o = m_realm.newObject();
    for (const Node* p : n->list) {
        if (p->text == "spread") {
            Value source = eval(p->b, env);
            if (source.isObject()) {
                for (const std::string& key : m_realm.ownKeys(source.asObject(), false, true))
                    m_realm.defineValue(o, key, m_realm.get(source, key), true);
            } else if (source.isString()) {
                const JsString& s = source.jsString();
                for (size_t i = 0; i < s.length(); ++i)
                    m_realm.defineValue(o, std::to_string(i), Value::string(toUtf8(std::u16string(1, s.unitAt(i)))), true);
            }
            continue;
        }
        std::string key = p->flag ? m_realm.toPropertyKey(eval(p->a, env)) : keyFromNode(p->a);
        if (p->text == "get" || p->text == "set") {
            Function* f = makeFunction(p->b, env, (p->text == "get" ? "get " : "set ") + key, o);
            Property* existing = o->properties.find(key);
            Property prop = existing && existing->accessor ? *existing : Property {};
            prop.accessor = true;
            (p->text == "get" ? prop.getter : prop.setter) = f;
            o->properties.set(key, prop);
            continue;
        }
        Value v;
        if (p->text == "method") {
            v = Value::object(makeFunction(p->b, env, key, o));
        } else {
            v = eval(p->b, env);
            if (v.isObject() && v.asObject()->isCallable() && (p->b->kind == NodeKind::Function || p->b->kind == NodeKind::Arrow) && p->b->text.empty())
                m_realm.defineValue(v.asObject(), "name", Value::string(key));
        }
        if (key == "__proto__" && !p->flag && p->text == "init") {
            if (v.isObject() || v.isNull())
                o->proto = v.isObject() ? v.asObject() : nullptr;
            continue;
        }
        Property prop;
        prop.value = v;
        o->properties.set(key, prop);
    }
    return Value::object(o);
}

Value Interpreter::evalClass(const Node* n, Environment* env)
{
    Object* protoParent = m_realm.objectPrototype;
    Object* ctorParent = m_realm.functionPrototype;
    bool derived = false;
    if (n->a) {
        Value parent = eval(n->a, env);
        derived = true;
        if (parent.isNull()) {
            protoParent = nullptr;
        } else {
            if (!m_realm.isCallable(parent))
                m_realm.throwError(ErrorType::TypeError, "Class extends value " + m_realm.describe(parent) + " is not a constructor");
            ctorParent = parent.asObject();
            Value pp = m_realm.get(parent, "prototype");
            protoParent = pp.isObject() ? pp.asObject() : nullptr;
        }
    }
    Environment* classEnv = m_realm.make<Environment>(env);
    Object* prototype = m_realm.make<Object>(Class::Object, protoParent);

    const Node* ctorMember = nullptr;
    for (const Node* m : n->list) {
        if (m->text == "constructor")
            ctorMember = m;
    }
    Function* F;
    if (ctorMember) {
        F = makeFunction(ctorMember->b, classEnv, n->text, prototype);
    } else {
        F = m_realm.make<Function>(m_realm.functionPrototype);
        F->program = m_program;
        F->scope = classEnv;
        F->defaultConstructor = true;
        m_realm.defineValue(F, "length", Value::number(0));
        m_realm.defineValue(F, "name", Value::string(n->text));
    }
    F->proto = ctorParent;
    F->classConstructor = true;
    F->constructor = true;
    F->derived = derived;
    F->strict = true;
    F->homeObject = prototype;
    Property protoProp;
    protoProp.value = Value::object(prototype);
    protoProp.writable = false;
    protoProp.enumerable = false;
    protoProp.configurable = false;
    F->properties.set("prototype", protoProp);
    m_realm.defineValue(prototype, "constructor", Value::object(F));

    std::vector<std::pair<const Node*, Value>> staticInits;
    for (const Node* m : n->list) {
        if (m == ctorMember)
            continue;
        Object* target = m->flag ? static_cast<Object*>(F) : prototype;
        if (m->text == "static-block") {
            staticInits.push_back({ m, Value::undefined() });
            continue;
        }
        std::string key = m->flag2 ? m_realm.toPropertyKey(eval(m->a, classEnv)) : keyFromNode(m->a);
        if (m->text == "field") {
            if (m->flag)
                staticInits.push_back({ m, Value::string(key) });
            else
                F->fields.push_back({ key, m->b });
            continue;
        }
        if (m->text == "get" || m->text == "set") {
            Function* f = makeFunction(m->b, classEnv, (m->text == "get" ? "get " : "set ") + key, target);
            Property* existing = target->properties.find(key);
            Property prop = existing && existing->accessor ? *existing : Property {};
            prop.accessor = true;
            prop.enumerable = false;
            (m->text == "get" ? prop.getter : prop.setter) = f;
            target->properties.set(key, prop);
            continue;
        }
        Function* f = makeFunction(m->b, classEnv, key, target);
        m_realm.defineValue(target, key, Value::object(f));
    }
    if (!n->text.empty())
        classEnv->bindings[n->text] = { Value::object(F), true };

    // Static fields and blocks run in order, with `this` = the class.
    for (const auto& [m, key] : staticInits) {
        Environment* staticEnv = m_realm.make<Environment>(classEnv);
        staticEnv->hasThis = true;
        staticEnv->thisValue = Value::object(F);
        staticEnv->function = F;
        if (m->text == "static-block") {
            hoist(m->b->a->list, staticEnv, staticEnv, false);
            execStatements(m->b->a->list, staticEnv);
        } else {
            Value v = m->b ? eval(m->b, staticEnv) : Value::undefined();
            m_realm.defineValue(F, key.asString(), v, true);
        }
    }
    return Value::object(F);
}

Value Interpreter::evalTemplate(const Node* n, Environment* env)
{
    std::string out;
    for (size_t i = 0; i < n->list.size(); ++i) {
        const Node* part = n->list[i];
        if (i % 2 == 0)
            out += part->text;
        else
            out += m_realm.toString(eval(part, env));
    }
    return Value::string(std::move(out));
}

Value Interpreter::evalTagged(const Node* n, Environment* env)
{
    RootedValues rooted(m_realm);
    Value thisArg;
    Value tag = n->a->kind == NodeKind::Member ? evalMember(n->a, env, &thisArg) : eval(n->a, env);
    rooted.values = { tag, thisArg };
    std::vector<Value> strings;
    std::vector<Value>& args = rooted.values;
    args.clear();
    for (size_t i = 0; i < n->b->list.size(); ++i) {
        if (i % 2 == 0)
            strings.push_back(Value::string(n->b->list[i]->text));
        else
            args.push_back(eval(n->b->list[i], env));
    }
    Object* stringsArray = m_realm.newArray(strings);
    m_realm.defineValue(stringsArray, "raw", Value::object(m_realm.newArray(strings)));
    args.insert(args.begin(), Value::object(stringsArray));
    std::vector<Value> callArgs = args;
    return m_realm.call(tag, thisArg, callArgs);
}

Value Interpreter::evalAwait(const Node* n, Environment* env)
{
    Value v = eval(n->a, env);
    CoroutineObject* co = m_realm.currentCoroutine;
    if (!co || !co->isAsync) {
        // Not in an async function body (can't wait): a settled promise
        // gives its value; anything else is itself.
        if (v.isObject()) {
            if (auto* p = dynamic_cast<PromiseObject*>(v.asObject())) {
                if (p->state == PromiseObject::State::Fulfilled)
                    return p->result;
                if (p->state == PromiseObject::State::Rejected)
                    throw ThrowException { p->result };
            }
        }
        return v;
    }
    PromiseObject* promise = toPromise(m_realm, v);
    whenSettled(m_realm, promise, [co](Realm&, bool fulfilled, const Value& result) {
        co->resume(result, fulfilled ? CoroutineObject::Mode::Next : CoroutineObject::Mode::Throw);
        co->settle();
    }, Value::object(co));
    return co->suspend(Value::undefined());
}

Value Interpreter::evalYield(const Node* n, Environment* env)
{
    CoroutineObject* co = m_realm.currentCoroutine;
    if (!co || co->isAsync)
        m_realm.throwError(ErrorType::SyntaxError, "yield outside a generator");
    Value v = n->a ? eval(n->a, env) : Value::undefined();
    if (!n->flag)
        return co->suspend(v);
    // yield*: hand over every value of the inner iterable.
    m_realm.iterate(v, [&](const Value& item) {
        co->suspend(item);
        return true;
    });
    return Value::undefined();
}

Value Interpreter::evalUnary(const Node* n, Environment* env)
{
    const std::string& op = n->text;
    if (op == "typeof") {
        if (n->a->kind == NodeKind::Identifier)
            return Value::string(m_realm.typeOf(lookup(n->a->text, env, true)));
        return Value::string(m_realm.typeOf(eval(n->a, env)));
    }
    if (op == "delete") {
        if (n->a->kind == NodeKind::Member) {
            Value base = eval(n->a->a, env);
            std::string key = memberKey(n->a, env);
            if (base.isObject())
                return Value::boolean(m_realm.deleteProperty(base.asObject(), key));
            return Value::boolean(true);
        }
        if (n->a->kind == NodeKind::OptionalChain)
            return Value::boolean(true);
        return Value::boolean(false);
    }
    Value v = eval(n->a, env);
    if (op == "!")
        return Value::boolean(!m_realm.toBoolean(v));
    if (op == "-")
        return Value::number(-m_realm.toNumber(v));
    if (op == "+")
        return Value::number(m_realm.toNumber(v));
    if (op == "~")
        return Value::number(static_cast<double>(~m_realm.toInt32(v)));
    if (op == "void")
        return Value::undefined();
    m_realm.throwError(ErrorType::SyntaxError, "unknown operator " + op);
}

Value Interpreter::evalBinary(const std::string& op, const Value& a, const Value& b)
{
    Realm& r = m_realm;
    switch (op[0]) {
    case '+':
        if (op == "+") {
            if (a.isNumber() && b.isNumber())
                return Value::number(a.asNumber() + b.asNumber());
            if (a.isString() && b.isString())
                return Value::string(a.asString() + b.asString());
            Value pa = r.toPrimitive(a), pb = r.toPrimitive(b);
            if (pa.isString() || pb.isString())
                return Value::string(r.toString(pa) + r.toString(pb));
            return Value::number(r.toNumber(pa) + r.toNumber(pb));
        }
        break;
    case '-':
        return Value::number(r.toNumber(a) - r.toNumber(b));
    case '*':
        if (op == "**")
            return Value::number(std::pow(r.toNumber(a), r.toNumber(b)));
        return Value::number(r.toNumber(a) * r.toNumber(b));
    case '/':
        return Value::number(r.toNumber(a) / r.toNumber(b));
    case '%':
        return Value::number(std::fmod(r.toNumber(a), r.toNumber(b)));
    case '=':
        if (op == "===")
            return Value::boolean(r.strictEquals(a, b));
        return Value::boolean(r.looseEquals(a, b));
    case '!':
        if (op == "!==")
            return Value::boolean(!r.strictEquals(a, b));
        return Value::boolean(!r.looseEquals(a, b));
    case '<':
    case '>': {
        if (op == "<<")
            return Value::number(static_cast<double>(r.toInt32(a) << (r.toUint32(b) & 31)));
        if (op == ">>")
            return Value::number(static_cast<double>(r.toInt32(a) >> (r.toUint32(b) & 31)));
        if (op == ">>>")
            return Value::number(static_cast<double>(r.toUint32(a) >> (r.toUint32(b) & 31)));
        Value pa = r.toPrimitive(a, "number"), pb = r.toPrimitive(b, "number");
        bool result;
        if (pa.isString() && pb.isString()) {
            const std::string &x = pa.asString(), &y = pb.asString();
            result = op == "<" ? x < y : op == ">" ? x > y : op == "<=" ? x <= y : x >= y;
        } else {
            double x = r.toNumber(pa), y = r.toNumber(pb);
            if (std::isnan(x) || std::isnan(y))
                return Value::boolean(false);
            result = op == "<" ? x < y : op == ">" ? x > y : op == "<=" ? x <= y : x >= y;
        }
        return Value::boolean(result);
    }
    case '&':
        return Value::number(static_cast<double>(r.toInt32(a) & r.toInt32(b)));
    case '|':
        return Value::number(static_cast<double>(r.toInt32(a) | r.toInt32(b)));
    case '^':
        return Value::number(static_cast<double>(r.toInt32(a) ^ r.toInt32(b)));
    case 'i':
        if (op == "instanceof") {
            if (!r.isCallable(b))
                r.throwError(ErrorType::TypeError, "Right-hand side of 'instanceof' is not callable");
            Object* target = b.asObject();
            while (auto* f = dynamic_cast<Function*>(target)) {
                if (!f->boundTarget)
                    break;
                target = f->boundTarget;
            }
            if (!a.isObject())
                return Value::boolean(false);
            Value proto = r.get(Value::object(target), "prototype");
            for (Object* o = a.asObject()->proto; o; o = o->proto) {
                if (proto.isObject() && o == proto.asObject())
                    return Value::boolean(true);
            }
            return Value::boolean(false);
        }
        if (op == "in") {
            if (!b.isObject())
                r.throwError(ErrorType::TypeError, "Cannot use 'in' operator to search for '" + r.toString(a) + "' in " + r.describe(b));
            return Value::boolean(r.hasProperty(b.asObject(), r.toPropertyKey(a)));
        }
        break;
    default:
        break;
    }
    r.throwError(ErrorType::SyntaxError, "unknown operator " + op);
}

Value Interpreter::evalAssign(const Node* n, Environment* env)
{
    const std::string& op = n->text;
    const Node* target = n->a;
    if (op == "=") {
        if (target->kind == NodeKind::Identifier) {
            Value v = eval(n->b, env);
            assignName(target->text, v, env);
            return v;
        }
        if (target->kind == NodeKind::Member) {
            Value base = target->a->kind == NodeKind::Super ? thisValue(env) : eval(target->a, env);
            std::string key = memberKey(target, env);
            Value v = eval(n->b, env);
            if (base.isNullish())
                m_realm.throwError(ErrorType::TypeError, "Cannot set properties of " + m_realm.toString(base) + " (setting '" + key + "')");
            m_realm.set(base, key, v);
            return v;
        }
        Value v = eval(n->b, env);
        bindPattern(target, v, env, kAssign);
        return v;
    }
    // Compound and logical assignment: read, combine, write.
    Value base;
    std::string key;
    Value current;
    if (target->kind == NodeKind::Identifier) {
        current = lookup(target->text, env);
    } else {
        base = eval(target->a, env);
        key = memberKey(target, env);
        current = m_realm.get(base, key);
    }
    Value result;
    if (op == "&&=" || op == "||=" || op == "?\?=") {
        bool assign = op == "&&=" ? m_realm.toBoolean(current) : op == "||=" ? !m_realm.toBoolean(current) : current.isNullish();
        if (!assign)
            return current;
        result = eval(n->b, env);
    } else {
        result = evalBinary(op.substr(0, op.size() - 1), current, eval(n->b, env));
    }
    if (target->kind == NodeKind::Identifier)
        assignName(target->text, result, env);
    else
        m_realm.set(base, key, result);
    return result;
}

Value Interpreter::evalUpdate(const Node* n, Environment* env)
{
    const Node* target = n->a;
    Value base;
    std::string key;
    double old;
    if (target->kind == NodeKind::Identifier) {
        old = m_realm.toNumber(lookup(target->text, env));
    } else if (target->kind == NodeKind::Member) {
        base = eval(target->a, env);
        key = memberKey(target, env);
        old = m_realm.toNumber(m_realm.get(base, key));
    } else {
        m_realm.throwError(ErrorType::SyntaxError, "Invalid left-hand side in update");
    }
    double now = n->text == "++" ? old + 1 : old - 1;
    if (target->kind == NodeKind::Identifier)
        assignName(target->text, Value::number(now), env);
    else
        m_realm.set(base, key, Value::number(now));
    return Value::number(n->flag ? now : old);
}

Value Interpreter::eval(const Node* n, Environment* env)
{
    switch (n->kind) {
    case NodeKind::Number:
        return Value::number(n->number);
    case NodeKind::String:
        return Value::string(n->text);
    case NodeKind::Boolean:
        return Value::boolean(n->flag);
    case NodeKind::Null:
        return Value::null();
    case NodeKind::Undefined:
        return Value::undefined();
    case NodeKind::Identifier:
        return lookup(n->text, env);
    case NodeKind::This:
        return thisValue(env);
    case NodeKind::NewTarget: {
        Environment* scope = thisScope(env);
        return scope && scope->newTarget ? Value::object(scope->newTarget) : Value::undefined();
    }
    case NodeKind::Template:
        return evalTemplate(n, env);
    case NodeKind::TaggedTemplate:
        return evalTagged(n, env);
    case NodeKind::Regex: {
        size_t slash = n->text.rfind('/');
        std::string pattern = n->text.substr(1, slash - 1), flags = n->text.substr(slash + 1);
        Value ctor = m_realm.get(Value::object(m_realm.global), "RegExp");
        Value args[] = { Value::string(pattern), Value::string(flags) };
        return m_realm.construct(ctor, args);
    }
    case NodeKind::Array:
        return evalArray(n, env);
    case NodeKind::Object:
        return evalObject(n, env);
    case NodeKind::Function:
    case NodeKind::Arrow: {
        if (n->kind == NodeKind::Function && !n->text.empty()) {
            // A named function expression can call itself by name.
            Environment* own = m_realm.make<Environment>(env);
            Function* f = makeFunction(n, own, n->text);
            own->bindings[n->text] = { Value::object(f), false };
            return Value::object(f);
        }
        return Value::object(makeFunction(n, env, n->text));
    }
    case NodeKind::Class:
        return evalClass(n, env);
    case NodeKind::Unary:
        return evalUnary(n, env);
    case NodeKind::Update:
        return evalUpdate(n, env);
    case NodeKind::Binary: {
        Value a = eval(n->a, env);
        Value b = eval(n->b, env);
        return evalBinary(n->text, a, b);
    }
    case NodeKind::Logical: {
        Value a = eval(n->a, env);
        if (n->text == "&&")
            return m_realm.toBoolean(a) ? eval(n->b, env) : a;
        if (n->text == "||")
            return m_realm.toBoolean(a) ? a : eval(n->b, env);
        return a.isNullish() ? eval(n->b, env) : a;
    }
    case NodeKind::Assign:
        return evalAssign(n, env);
    case NodeKind::Conditional:
        return m_realm.toBoolean(eval(n->a, env)) ? eval(n->b, env) : eval(n->c, env);
    case NodeKind::Call:
        return evalCall(n, env);
    case NodeKind::New:
        return evalNew(n, env);
    case NodeKind::Member:
        return evalMember(n, env);
    case NodeKind::OptionalChain:
        try {
            return eval(n->a, env);
        } catch (ShortCircuit&) {
            return Value::undefined();
        }
    case NodeKind::Sequence: {
        Value v;
        for (const Node* e : n->list)
            v = eval(e, env);
        return v;
    }
    case NodeKind::Await:
        return evalAwait(n, env);
    case NodeKind::Yield:
        return evalYield(n, env);
    case NodeKind::Super:
        return superBase(env);
    case NodeKind::Spread:
        m_realm.throwError(ErrorType::SyntaxError, "unexpected spread");
    default:
        m_realm.throwError(ErrorType::SyntaxError, "unsupported syntax");
    }
}

} // namespace

// ---------------------------------------------------------------------------
// Realm: running scripts, calls
// ---------------------------------------------------------------------------

std::expected<Value, std::string> Realm::evaluate(std::string_view source, std::string name)
{
    std::shared_ptr<Program> program;
    try {
        program = parse(source, name);
    } catch (const SyntaxError& e) {
        return std::unexpected("SyntaxError: " + e.message + " (" + name + ":" + std::to_string(e.line) + ")");
    }
    programs.push_back(program);
    bool outermost = callDepth == 0;
    if (outermost) {
        deadline = timeLimit.count() > 0 ? std::chrono::steady_clock::now() + timeLimit : std::chrono::steady_clock::time_point::max();
        currentScript = name;
    }
    Interpreter interpreter(*this, program);
    Value completion;
    struct ResetDeadline {
        Realm& r;
        bool active;
        ~ResetDeadline()
        {
            if (active)
                r.deadline = std::chrono::steady_clock::time_point::max();
        }
    } reset { *this, outermost };
    try {
        interpreter.hoist(program->root->list, globalScope, globalScope, true);
        completion = interpreter.execStatements(program->root->list, globalScope).value;
    } catch (ThrowException& e) {
        std::string message;
        try {
            message = e.value.isObject() && e.value.asObject()->cls == Class::Error ? toString(e.value) : "Uncaught " + toString(e.value);
        } catch (...) {
            message = "Uncaught exception";
        }
        return std::unexpected(message + " (" + name + ":" + std::to_string(currentLine) + ")");
    } catch (Terminated&) {
        callDepth = 0;
        return std::unexpected("script stopped: it ran longer than " + std::to_string(timeLimit.count()) + " ms (" + name + ")");
    } catch (ShortCircuit&) {
        return Value::undefined();
    }
    if (outermost) {
        runMicrotasks();
        maybeCollectGarbage();
    }
    return completion;
}

void Realm::checkInterrupt()
{
    if (++interruptCounter % 4096 == 0 && std::chrono::steady_clock::now() > deadline)
        throw Terminated {};
}

Value Realm::call(const Value& function, const Value& thisValue, std::span<const Value> args)
{
    if (!isCallable(function))
        throwError(ErrorType::TypeError, describe(function) + " is not a function");
    return callFunction(*this, static_cast<Function*>(function.asObject()), thisValue, args, nullptr, nullptr);
}

Value Realm::construct(const Value& constructor, std::span<const Value> args, Object* newTarget)
{
    auto* f = constructor.isObject() ? dynamic_cast<Function*>(constructor.asObject()) : nullptr;
    if (!f || !(f->constructor || f->boundTarget))
        throwError(ErrorType::TypeError, describe(constructor) + " is not a constructor");
    if (!newTarget)
        newTarget = f;
    if (f->native || f->boundTarget)
        return callFunction(*this, f, Value::undefined(), args, newTarget, nullptr);
    Value thisValue;
    if (!f->derived) {
        Value proto = get(Value::object(newTarget), "prototype");
        thisValue = Value::object(make<Object>(Class::Object, proto.isObject() ? proto.asObject() : objectPrototype));
    }
    Value finalThis;
    Value result = callFunction(*this, f, thisValue, args, newTarget, &finalThis);
    if (result.isObject())
        return result;
    if (finalThis.isUndefined())
        throwError(ErrorType::ReferenceError, "Derived constructors must call super()");
    return finalThis;
}

} // namespace talon::js
