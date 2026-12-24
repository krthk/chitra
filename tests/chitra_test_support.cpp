// Core tests: shared definitions that must exist once in the executable.
#include "chitra_test_support.h"

namespace chitra_test {

// External non-inlined symbol so -rdynamic + dladdr reliably resolve it in Debug backtraces.
extern "C" __attribute__((noinline)) void chitraTestBlockingGuiOperation(unsigned long ms) {
    QThread::msleep(ms);
}

// Runs before main() when CHITRA_TEST_ALLOCATOR_PROBE is set, in a process with a
// fresh heap: frees an 8 MiB block (raising glibc's dynamic mmap threshold), then
// exits 0 if a 4 MiB block still gets its own mapping, 1 if it came from the heap.
const int allocatorProbe = [] {
    const char *mode = getenv("CHITRA_TEST_ALLOCATOR_PROBE");
    if (!mode)
        return 0;
    if (strcmp(mode, "tuned") == 0)
        chitra::memory::tuneAllocator();
    auto *big = static_cast<char *>(malloc(8 << 20));
    memset(big, 1, 8 << 20);
    asm volatile("" : : "r"(big) : "memory");
    free(big);
    const size_t before = mallinfo2().hblks;
    auto *block = static_cast<char *>(malloc(4 << 20));
    memset(block, 1, 4 << 20);
    asm volatile("" : : "r"(block) : "memory");
    const size_t during = mallinfo2().hblks;
    free(block);
    _exit(during == before + 1 ? 0 : 1);
}();

} // namespace chitra_test
