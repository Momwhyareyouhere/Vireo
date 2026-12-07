#include "talon/script/Engine.h"

#include <iostream>

#include <quickjs.h>

namespace talon::script {

namespace {

// Engine-level JavaScript: console, value rendering, base64, small gaps.
const char* kPrelude = R"JS(
(() => {
  const g = globalThis;
  const quote = s => "'" + s.replace(/\\/g, '\\\\').replace(/'/g, "\\'").replace(/\n/g, '\\n') + "'";
  function inspect(v, depth, top) {
    switch (typeof v) {
      case 'string': return top ? v : quote(v);
      case 'number': return Object.is(v, -0) ? '-0' : String(v);
      case 'bigint': return v + 'n';
      case 'symbol': return v.toString();
      case 'undefined': return 'undefined';
      case 'function': return '[Function: ' + (v.name || 'anonymous') + ']';
      case 'boolean': return String(v);
    }
    if (v === null) return 'null';
    if (v instanceof Error) return v.stack ? (v.name + ': ' + v.message) : String(v);
    if (v instanceof Date) return isNaN(v) ? 'Invalid Date' : v.toISOString();
    if (v instanceof RegExp) return String(v);
    if (typeof Node !== 'undefined' && v instanceof Node) return v.__describe();
    if (depth > 2) return Array.isArray(v) ? '[Array]' : '[Object]';
    if (Array.isArray(v)) {
      if (v.length === 0) return '[]';
      const items = v.slice(0, 100).map(x => inspect(x, depth + 1, false));
      if (v.length > 100) items.push('... ' + (v.length - 100) + ' more items');
      return '[ ' + items.join(', ') + ' ]';
    }
    if (v instanceof Map) {
      const items = [...v].map(([k, x]) => inspect(k, depth + 1, false) + ' => ' + inspect(x, depth + 1, false));
      return 'Map(' + v.size + ') ' + (items.length ? '{ ' + items.join(', ') + ' }' : '{}');
    }
    if (v instanceof Set) {
      const items = [...v].map(x => inspect(x, depth + 1, false));
      return 'Set(' + v.size + ') ' + (items.length ? '{ ' + items.join(', ') + ' }' : '{}');
    }
    if (v instanceof Promise) return 'Promise {}';
    const keys = Object.keys(v);
    if (keys.length === 0) return '{}';
    const items = keys.slice(0, 50).map(k => {
      const d = Object.getOwnPropertyDescriptor(v, k);
      const name = /^[A-Za-z_$][\w$]*$/.test(k) ? k : quote(k);
      return name + ': ' + (d && (d.get || d.set) ? '[Getter/Setter]' : inspect(v[k], depth + 1, false));
    });
    return '{ ' + items.join(', ') + ' }';
  }
  Object.defineProperty(g, '__inspect', { value: (v, quoteTop) => inspect(v, 0, !quoteTop) });

  const log = g.__nativeLog;
  delete g.__nativeLog;
  const format = args => args.map(a => inspect(a, 0, true)).join(' ');
  const console = {};
  for (const level of ['log', 'info', 'warn', 'error', 'debug', 'trace'])
    console[level] = (...args) => log(level, format(args));
  for (const name of ['group', 'groupCollapsed', 'groupEnd', 'time', 'timeEnd', 'timeLog', 'count', 'countReset', 'table', 'dir', 'dirxml', 'clear'])
    console[name] = () => {};
  console.assert = (ok, ...args) => { if (!ok) log('error', 'Assertion failed: ' + format(args)); };
  g.console = console;

  const chars = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/';
  g.btoa = s => {
    s = String(s);
    let out = '';
    for (let i = 0; i < s.length; i += 3) {
      const a = s.charCodeAt(i), b = s.charCodeAt(i + 1), c = s.charCodeAt(i + 2);
      if (a > 255 || b > 255 || c > 255) throw new DOMException('The string to be encoded contains characters outside of the Latin1 range.', 'InvalidCharacterError');
      const n = (a << 16) | ((b || 0) << 8) | (c || 0);
      out += chars[n >> 18] + chars[(n >> 12) & 63] + (i + 1 < s.length ? chars[(n >> 6) & 63] : '=') + (i + 2 < s.length ? chars[n & 63] : '=');
    }
    return out;
  };
  g.atob = s => {
    s = String(s).replace(/[\t\n\f\r ]/g, '').replace(/=+$/, '');
    if (/[^A-Za-z0-9+/]/.test(s) || s.length % 4 === 1) throw new DOMException('The string to be decoded is not correctly encoded.', 'InvalidCharacterError');
    let out = '', buffer = 0, bits = 0;
    for (const ch of s) {
      buffer = (buffer << 6) | chars.indexOf(ch);
      bits += 6;
      if (bits >= 8) { bits -= 8; out += String.fromCharCode((buffer >> bits) & 255); }
    }
    return out;
  };

  class DOMException extends Error {
    constructor(message = '', name = 'Error') { super(message); this.name = name; }
    get code() { return 0; }
  }
  g.DOMException = DOMException;
  if (typeof g.queueMicrotask !== 'function')
    g.queueMicrotask = fn => { Promise.resolve().then(fn); };
  if (typeof g.structuredClone !== 'function')
    g.structuredClone = v => v === undefined ? undefined : JSON.parse(JSON.stringify(v));
})();
)JS";

JSValue nativeLog(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv)
{
    auto* engine = static_cast<Engine*>(JS_GetContextOpaque(ctx));
    const char* level = argc > 0 ? JS_ToCString(ctx, argv[0]) : nullptr;
    const char* text = argc > 1 ? JS_ToCString(ctx, argv[1]) : nullptr;
    if (engine && engine->console)
        engine->console(level ? level : "log", text ? text : "");
    JS_FreeCString(ctx, level);
    JS_FreeCString(ctx, text);
    return JS_UNDEFINED;
}

char* normalizeModule(JSContext* ctx, const char* base, const char* name, void*)
{
    auto* engine = static_cast<Engine*>(JS_GetContextOpaque(ctx));
    auto url = engine && engine->resolveModule ? engine->resolveModule(name, base) : std::nullopt;
    if (!url) {
        JS_ThrowTypeError(ctx, "Failed to resolve module specifier \"%s\"", name);
        return nullptr;
    }
    return js_strdup(ctx, url->c_str());
}

// Compiles a module and sets import.meta.url; nullptr (with an exception) on failure.
JSModuleDef* compileModule(JSContext* ctx, const std::string& source, const char* name)
{
    JSValue compiled = JS_Eval(ctx, source.c_str(), source.size(), name, JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
    if (JS_IsException(compiled))
        return nullptr;
    auto* module = static_cast<JSModuleDef*>(JS_VALUE_GET_PTR(compiled));
    JSValue meta = JS_GetImportMeta(ctx, module);
    JS_SetPropertyStr(ctx, meta, "url", JS_NewString(ctx, name));
    JS_FreeValue(ctx, meta);
    JS_FreeValue(ctx, compiled);
    return module;
}

} // namespace

JSModuleDef* moduleLoader(JSContext* ctx, const char* name, void*)
{
    auto* engine = static_cast<Engine*>(JS_GetContextOpaque(ctx));
    auto began = std::chrono::steady_clock::now();
    auto source = engine && engine->loadModule ? engine->loadModule(name) : std::nullopt;
    if (engine)
        engine->excludeTime(std::chrono::steady_clock::now() - began); // downloading isn't running
    if (!source) {
        JS_ThrowReferenceError(ctx, "could not load module '%s'", name);
        return nullptr;
    }
    return compileModule(ctx, *source, name);
}

void dynamicImport(JSContext* ctx, const char* base, const char* specifier, JSValue token, JSValueConst, void*)
{
    auto* engine = static_cast<Engine*>(JS_GetContextOpaque(ctx));
    double id = engine->queueImport(new JSValue(token), base ? base : "", specifier ? specifier : "");
    auto url = engine->resolveModule ? engine->resolveModule(specifier, base ? base : "") : std::nullopt;
    if (engine->startImport && url)
        engine->startImport(*url, id); // finishImport(id) comes later
    else
        engine->finishImport(id); // loads now (or fails to resolve)
}

void Engine::finishImport(double id)
{
    auto it = m_imports.find(id);
    if (it == m_imports.end())
        return;
    PendingImport pending = std::move(it->second);
    m_imports.erase(it);
    JS_UpdateStackTop(m_runtime);
    beginTask();
    JSValue promise = JS_LoadModule(m_context, pending.base.c_str(), pending.specifier.c_str(), JS_UNDEFINED);
    JSValue exception = JS_UNDEFINED;
    if (JS_IsException(promise))
        exception = JS_GetException(m_context);
    auto* token = static_cast<JSValue*>(pending.token);
    JS_FinishDynamicImport(m_context, *token, promise, exception);
    delete token;
    runJobs();
}

double Engine::queueImport(void* token, std::string base, std::string specifier)
{
    double id = ++m_nextImport;
    m_imports[id] = { token, std::move(base), std::move(specifier) };
    return id;
}

void Engine::excludeTime(std::chrono::steady_clock::duration spent)
{
    if (m_deadline != std::chrono::steady_clock::time_point::max())
        m_deadline += std::chrono::duration_cast<std::chrono::steady_clock::duration>(spent);
}

int interruptHandler(JSContext*, void* opaque)
{
    auto* engine = static_cast<Engine*>(opaque);
    return std::chrono::steady_clock::now() > engine->m_deadline ? 1 : 0;
}

Engine::Engine()
{
    m_runtime = JS_NewRuntime();
    JS_SetMemoryLimit(m_runtime, 256u << 20); // a page's scripts can't take the machine down
    JS_SetMaxStackSize(m_runtime, 1u << 20);
    m_context = JS_NewContext(m_runtime);
    JS_SetContextOpaque(m_context, this);
    m_deadline = std::chrono::steady_clock::time_point::max();
    JS_SetInterruptHandler(m_runtime, interruptHandler, this);
    JS_SetModuleLoaderFunc(m_runtime, normalizeModule, moduleLoader, this);
    JS_SetDynamicImportFunc(m_runtime, dynamicImport, this);
    console = [](std::string_view level, std::string_view text) { std::cerr << "[js " << level << "] " << text << "\n"; };

    JSValue global = JS_GetGlobalObject(m_context);
    JS_SetPropertyStr(m_context, global, "__nativeLog", JS_NewCFunction(m_context, nativeLog, "log", 2));
    JS_FreeValue(m_context, global);
    JSValue r = JS_Eval(m_context, kPrelude, std::char_traits<char>::length(kPrelude), "<prelude>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(r))
        std::cerr << "vireo: script prelude failed: " << takeException() << "\n";
    JS_FreeValue(m_context, r);
}

Engine::~Engine()
{
    for (auto& [id, pending] : m_imports) { // QuickJS needs every import finished
        auto* token = static_cast<JSValue*>(pending.token);
        JS_FinishDynamicImport(m_context, *token, JS_EXCEPTION, JS_NewString(m_context, "page closed"));
        delete token;
    }
    m_imports.clear();
    JS_FreeContext(m_context);
    JS_FreeRuntime(m_runtime);
}

void Engine::beginTask()
{
    m_deadline = timeLimit.count() > 0 ? std::chrono::steady_clock::now() + timeLimit : std::chrono::steady_clock::time_point::max();
}

std::string Engine::describe(void* valuePointer)
{
    JSValue e = *static_cast<JSValue*>(valuePointer);
    std::string out;
    if (JS_IsError(e)) {
        JSValue name = JS_GetPropertyStr(m_context, e, "name"), message = JS_GetPropertyStr(m_context, e, "message"), stack = JS_GetPropertyStr(m_context, e, "stack");
        const char* n = JS_ToCString(m_context, name);
        const char* m = JS_ToCString(m_context, message);
        const char* st = JS_IsString(stack) ? JS_ToCString(m_context, stack) : nullptr;
        out = std::string(n ? n : "Error") + ": " + (m ? m : "");
        if (st) {
            // The first frame says where: "    at foo (script:3:5)".
            std::string frames = st;
            size_t at = frames.find("at ");
            if (at != std::string::npos) {
                size_t end = frames.find('\n', at);
                std::string frame = frames.substr(at + 3, end == std::string::npos ? std::string::npos : end - at - 3);
                size_t open = frame.rfind('('), close = frame.rfind(')');
                if (open != std::string::npos && close != std::string::npos && close > open)
                    frame = frame.substr(open + 1, close - open - 1); // "fn (file:3:5)" -> "file:3:5"
                out += " (" + frame + ")";
            }
        }
        JS_FreeCString(m_context, n);
        JS_FreeCString(m_context, m);
        JS_FreeCString(m_context, st);
        JS_FreeValue(m_context, name);
        JS_FreeValue(m_context, message);
        JS_FreeValue(m_context, stack);
    } else {
        const char* text = JS_ToCString(m_context, e);
        out = std::string("Uncaught ") + (text ? text : "exception");
        JS_FreeCString(m_context, text);
    }
    if (out.find("interrupted") != std::string::npos) {
        size_t where = out.rfind(" (");
        out = "script stopped: it ran longer than " + std::to_string(timeLimit.count()) + " ms" + (where != std::string::npos ? out.substr(where) : "");
    }
    return out;
}

std::string Engine::takeException()
{
    JSValue e = JS_GetException(m_context);
    std::string out = describe(&e);
    JS_FreeValue(m_context, e);
    return out;
}

void Engine::runJobs()
{
    JS_UpdateStackTop(m_runtime);
    for (int i = 0; i < 100000; ++i) {
        JSContext* ctx = nullptr;
        int r = JS_ExecutePendingJob(m_runtime, &ctx);
        if (r == 0)
            break;
        if (r < 0 && console)
            console("error", "Uncaught (in promise) " + takeException());
    }
}

std::expected<void, std::string> Engine::evaluateModule(std::string_view source, const std::string& name)
{
    JS_UpdateStackTop(m_runtime);
    std::string text(source);
    JSModuleDef* module = compileModule(m_context, text, name.c_str());
    if (!module) {
        std::string error = takeException();
        runJobs();
        return std::unexpected(error);
    }
    // Evaluating gives a promise (modules may await at the top level).
    JSValue result = JS_EvalFunction(m_context, JS_DupValue(m_context, JS_MKPTR(JS_TAG_MODULE, module)));
    std::expected<void, std::string> outcome;
    if (JS_IsException(result)) {
        outcome = std::unexpected(takeException());
    } else {
        runJobs();
        if (JS_PromiseState(m_context, result) == JS_PROMISE_REJECTED) {
            JSValue reason = JS_PromiseResult(m_context, result);
            outcome = std::unexpected(describe(&reason));
            JS_FreeValue(m_context, reason);
        }
    }
    JS_FreeValue(m_context, result);
    runJobs();
    return outcome;
}

std::vector<std::pair<std::string, std::string>> Engine::jsonStrings(const std::string& json, const char* key)
{
    std::vector<std::pair<std::string, std::string>> out;
    JSValue parsed = JS_ParseJSON(m_context, json.c_str(), json.size(), "<json>");
    if (JS_IsException(parsed)) {
        takeException();
        return out;
    }
    JSValue object = JS_GetPropertyStr(m_context, parsed, key);
    JSPropertyEnum* properties = nullptr;
    uint32_t count = 0;
    if (JS_IsObject(object) && JS_GetOwnPropertyNames(m_context, &properties, &count, object, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) == 0) {
        for (uint32_t i = 0; i < count; ++i) {
            const char* name = JS_AtomToCString(m_context, properties[i].atom);
            JSValue value = JS_GetProperty(m_context, object, properties[i].atom);
            if (name && JS_IsString(value)) {
                const char* v = JS_ToCString(m_context, value);
                out.push_back({ name, v ? v : "" });
                JS_FreeCString(m_context, v);
            }
            JS_FreeCString(m_context, name);
            JS_FreeValue(m_context, value);
        }
        JS_FreePropertyEnum(m_context, properties, count);
    }
    JS_FreeValue(m_context, object);
    JS_FreeValue(m_context, parsed);
    return out;
}

std::expected<std::string, std::string> Engine::evaluate(std::string_view source, const std::string& name, bool quoteStrings)
{
    JS_UpdateStackTop(m_runtime);
    std::string text(source); // QuickJS wants a terminating NUL
    JSValue result = JS_Eval(m_context, text.c_str(), text.size(), name.c_str(), JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(result)) {
        std::string error = takeException();
        runJobs();
        return std::unexpected(error);
    }
    std::string rendered;
    JSValue global = JS_GetGlobalObject(m_context);
    JSValue inspect = JS_GetPropertyStr(m_context, global, "__inspect");
    JSValue args[] = { result, JS_NewBool(m_context, quoteStrings) };
    JSValue shown = JS_Call(m_context, inspect, JS_UNDEFINED, 2, args);
    if (!JS_IsException(shown)) {
        const char* s = JS_ToCString(m_context, shown);
        rendered = s ? s : "";
        JS_FreeCString(m_context, s);
    } else {
        rendered = takeException();
    }
    JS_FreeValue(m_context, shown);
    JS_FreeValue(m_context, inspect);
    JS_FreeValue(m_context, global);
    JS_FreeValue(m_context, result);
    runJobs();
    return rendered;
}

} // namespace talon::script
