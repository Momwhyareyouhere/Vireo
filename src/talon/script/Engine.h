#pragma once

#include <chrono>
#include <expected>
#include <functional>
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

private:
    JSRuntime* m_runtime;
    JSContext* m_context;
    std::chrono::steady_clock::time_point m_deadline {};
    friend int interruptHandler(JSContext*, void*);
};

} // namespace talon::script
