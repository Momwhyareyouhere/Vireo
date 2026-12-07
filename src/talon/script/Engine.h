#pragma once

#include <chrono>
#include <expected>
#include <functional>
#include <map>
#include <optional>
#include <utility>
#include <vector>
#include <string>
#include <string_view>

struct JSRuntime;
struct JSContext;

// JavaScript, run by QuickJS-ng (one engine per page).
namespace talon::script {

class Engine {
public:
    Engine();
    ~Engine();
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    // Runs a script. The result is rendered like console.log renders a
    // value (strings quoted when `quoteStrings`); on an uncaught exception
    // returns its message and where it happened.
    std::expected<std::string, std::string> evaluate(std::string_view source, const std::string& name = "script", bool quoteStrings = false);

    // Runs a module script (type="module"): its imports are resolved with
    // resolveModule and loaded with loadModule. `name` is its URL.
    std::expected<void, std::string> evaluateModule(std::string_view source, const std::string& name);
    // "./a.js" imported by base -> the module's URL (nullopt: can't).
    std::function<std::optional<std::string>(const std::string& specifier, const std::string& base)> resolveModule;
    // A module's source, fetched by URL (nullopt: failed). Time spent here
    // doesn't count against the script time limit.
    std::function<std::optional<std::string>(const std::string& url)> loadModule;
    // import(): download `url` (and what it imports) in the background,
    // then call finishImport(id). Without this, import() loads right away.
    std::function<void(const std::string& url, double id)> startImport;
    void finishImport(double id);

    // The string properties of a JSON object's member (`key`), e.g. an
    // import map's "imports".
    std::vector<std::pair<std::string, std::string>> jsonStrings(const std::string& json, const char* key);

    // Runs promise jobs until none are left (after every script and task).
    void runJobs();

    // Starts a task (a script, an event, a timer): scripts that run longer
    // than the limit are stopped.
    void beginTask();
    std::chrono::milliseconds timeLimit { 5000 };

    // console.log and friends (default: stderr).
    std::function<void(std::string_view level, std::string_view text)> console;

    // What native functions find through the context (the DOM bindings).
    void* bindings = nullptr;

    JSRuntime* runtime() const { return m_runtime; }
    JSContext* context() const { return m_context; }

    // The text of the pending exception (and clears it).
    std::string takeException();
    // An error value as text ("TypeError: x (file:3:5)").
    std::string describe(void* value);

private:
    JSRuntime* m_runtime;
    JSContext* m_context;
    std::chrono::steady_clock::time_point m_deadline {};
    struct PendingImport {
        void* token; // a heap JSValue
        std::string base, specifier;
    };
    std::map<double, PendingImport> m_imports;
    double m_nextImport = 0;
    friend int interruptHandler(JSContext*, void*);

public: // for the module callbacks in Engine.cpp
    double queueImport(void* token, std::string base, std::string specifier);
    void excludeTime(std::chrono::steady_clock::duration spent);
};

} // namespace talon::script
