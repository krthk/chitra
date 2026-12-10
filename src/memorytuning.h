// Process-wide allocator settings and memory release (F0.8c).

#pragma once

#include <cstddef>

namespace chitra::memory {

// Allocations at least this big get their own mapping and go back to the OS when freed.
constexpr std::size_t kMmapThresholdBytes = 64 * 1024;

// Call first thing in main(), before any thread starts. glibc normally raises
// its mmap threshold each time a large block is freed (up to 32 MiB), after
// which decoded thumbnails (~100-600 KiB each, decoded on pool threads) land in
// per-thread arenas that fragment: at 300k the bench held ~150 MB freed but
// unreturned. A fixed threshold returns each image's memory when it is freed.
void tuneAllocator();

// Gives free heap pages back to the OS (malloc_trim). Takes a few ms on a large
// heap, so call it off the GUI thread.
void releaseFreeMemory();

} // namespace chitra::memory
