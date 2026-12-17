// Prints where a std::bad_alloc was thrown, for the Qt test suites.
//
// QTest catches an exception that escapes a test function, reports only "Caught unhandled
// exception" and rethrows it from its own frame, so the abort that follows has lost the
// stack that threw (#345). This wraps the C++ runtime's __cxa_throw, which every throw
// in the process goes through (the executable's definition wins over libstdc++'s), and
// prints the throwing thread's stack for allocation failures before throwing as usual.
// Nothing else is changed: the exception still fails the test.

#include <atomic>
#include <cstdio>
#include <new>
#include <typeinfo>

#include <dlfcn.h>
#include <execinfo.h>
#include <unistd.h>

namespace {

std::atomic<int> g_badAllocThrows{0};

using CxaThrow = void (*)(void *, std::type_info *, void (*)(void *));

void printStack(const std::type_info &type) {
    void *frames[64];
    const int count = ::backtrace(frames, 64);
    std::fprintf(stderr, "chitra: %s thrown on thread %ld at:\n", type.name(), long(::gettid()));
    std::fflush(stderr);
    // Writes straight to the fd: no allocation while allocation is failing. Frames show
    // module(+offset) or symbol names (the test executables link with -rdynamic).
    ::backtrace_symbols_fd(frames, count, STDERR_FILENO);
}

} // namespace

// How many allocation failures were thrown, for the test that checks this file works.
extern "C" int chitraBadAllocThrows() {
    return g_badAllocThrows.load();
}

extern "C" [[noreturn]] void __cxa_throw(void *thrown, std::type_info *type, void (*destroy)(void *)) {
    static const auto next = reinterpret_cast<CxaThrow>(::dlsym(RTLD_NEXT, "__cxa_throw"));
    if (type && (*type == typeid(std::bad_alloc) || *type == typeid(std::bad_array_new_length))
        && g_badAllocThrows.fetch_add(1) < 8)
        printStack(*type);
    next(thrown, type, destroy);
    __builtin_unreachable();
}
