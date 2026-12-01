#pragma once

#include <cstddef>
#include <exception>
#include <functional>

#include <ucontext.h>

namespace talon::js {

// A coroutine with its own stack (for async functions and generators).
// The stack is reserved, not committed: only the pages a coroutine
// actually touches use memory.
class Fiber {
public:
    explicit Fiber(std::function<void()> body, size_t stackSize = 4 << 20);
    ~Fiber();
    Fiber(const Fiber&) = delete;
    Fiber& operator=(const Fiber&) = delete;

    // Runs the fiber until it suspends or finishes. Exceptions escaping the
    // body are rethrown here.
    void resume();
    // Called from inside the fiber: back to whoever resumed it.
    void suspend();

    bool started() const { return m_started; }
    bool finished() const { return m_finished; }
    bool running() const { return m_running; }

    // The fiber running on this thread (nullptr on the main stack).
    static Fiber* current();

    // For the garbage collector: the memory to scan while suspended (the
    // used part of the stack, and the saved registers).
    template<typename F>
    void forEachRoot(F&& scan) const
    {
        if (!m_started || m_finished || m_running)
            return;
        scan(m_stackPointer, m_stackTop);
        scan(&m_context, reinterpret_cast<const char*>(&m_context) + sizeof m_context);
    }
    // Lowest usable stack address (for overflow checks).
    const char* stackLimit() const { return m_stackLimit; }

private:
    static void entry();

    std::function<void()> m_body;
    ucontext_t m_context {};
    ucontext_t m_caller {};
    char* m_stack = nullptr;
    size_t m_stackSize;
    const char* m_stackTop = nullptr;
    const char* m_stackLimit = nullptr;
    const void* m_stackPointer = nullptr; // where the suspended stack ends
    bool m_started = false;
    bool m_finished = false;
    bool m_running = false;
    Fiber* m_previous = nullptr;
    std::exception_ptr m_exception;
};

} // namespace talon::js
