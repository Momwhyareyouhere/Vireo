#include "talon/js/Fiber.h"

#include <stdexcept>

#include <sys/mman.h>
#include <unistd.h>

namespace talon::js {

namespace {
thread_local Fiber* t_current = nullptr;
thread_local Fiber* t_starting = nullptr;
} // namespace

Fiber::Fiber(std::function<void()> body, size_t stackSize) : m_body(std::move(body)), m_stackSize(stackSize) {}

Fiber::~Fiber()
{
    if (m_stack)
        munmap(m_stack, m_stackSize);
}

Fiber* Fiber::current() { return t_current; }

void Fiber::entry()
{
    Fiber* self = t_starting;
    try {
        self->m_body();
    } catch (...) {
        self->m_exception = std::current_exception();
    }
    self->m_finished = true;
    // Returning switches to uc_link (the resumer's context).
}

void Fiber::resume()
{
    if (m_finished || m_running)
        return;
    if (!m_started) {
        // Reserve the stack; pages are committed as they're touched. The
        // lowest page is a guard so an overflow faults instead of
        // corrupting memory.
        void* memory = mmap(nullptr, m_stackSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_STACK, -1, 0);
        if (memory == MAP_FAILED)
            throw std::runtime_error("cannot allocate a coroutine stack");
        m_stack = static_cast<char*>(memory);
        auto page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
        mprotect(m_stack, page, PROT_NONE);
        m_stackTop = m_stack + m_stackSize;
        m_stackLimit = m_stack + page + 64 * 1024; // keep a margin for C++ frames
        getcontext(&m_context);
        m_context.uc_stack.ss_sp = m_stack;
        m_context.uc_stack.ss_size = m_stackSize;
        m_context.uc_link = &m_caller;
        makecontext(&m_context, &Fiber::entry, 0);
        m_started = true;
        t_starting = this;
    }
    m_previous = t_current;
    t_current = this;
    m_running = true;
    swapcontext(&m_caller, &m_context);
    m_running = false;
    t_current = m_previous;
    if (m_exception) {
        auto e = m_exception;
        m_exception = nullptr;
        std::rethrow_exception(e);
    }
}

void Fiber::suspend()
{
    char marker;
    m_stackPointer = &marker; // everything above this is live
    swapcontext(&m_context, &m_caller);
}

} // namespace talon::js
