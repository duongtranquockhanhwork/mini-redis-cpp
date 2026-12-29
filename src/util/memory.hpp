#pragma once

#include <cstddef>

namespace mr {

// Bytes currently handed out by operator new, as the allocator sees them
// (including its rounding). memory.cpp replaces the global operators to count.
std::size_t allocatedBytes();

// Zeroed memory from calloc, included in the count above. Large blocks come
// straight from the kernel, which zeroes each page on first use instead of all
// of them now; that keeps allocating a big hash table fast.
void* allocateZeroed(std::size_t bytes);
void releaseZeroed(void* p) noexcept;

// Resident set size from /proc, or 0 when unavailable.
std::size_t residentBytes();

}  // namespace mr
