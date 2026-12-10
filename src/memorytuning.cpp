#include "memorytuning.h"

#if defined(__GLIBC__)
#include <malloc.h>
#endif

namespace chitra::memory {

void tuneAllocator() {
#if defined(__GLIBC__)
    // Fixing the threshold also turns off glibc's dynamic adjustment of it and
    // of the trim threshold, so the main heap is trimmed eagerly as well.
    mallopt(M_MMAP_THRESHOLD, int(kMmapThresholdBytes));
#endif
}

void releaseFreeMemory() {
#if defined(__GLIBC__)
    malloc_trim(0);
#endif
}

} // namespace chitra::memory
