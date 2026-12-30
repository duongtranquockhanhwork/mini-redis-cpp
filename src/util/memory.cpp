#include "util/memory.hpp"

#include <malloc.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <new>

namespace {

// Relaxed is enough: the value is a statistic, it orders nothing.
std::atomic<std::size_t> g_allocated{0};

void* countedAlloc(std::size_t size) {
    void* p = std::malloc(size ? size : 1);
    if (p == nullptr) throw std::bad_alloc();
    g_allocated.fetch_add(malloc_usable_size(p), std::memory_order_relaxed);
    return p;
}

void countedFree(void* p) noexcept {
    if (p == nullptr) return;
    g_allocated.fetch_sub(malloc_usable_size(p), std::memory_order_relaxed);
    std::free(p);
}

}  // namespace

// The array forms in the standard library forward to these. Over-aligned forms
// are not replaced; nothing here allocates such types.
void* operator new(std::size_t size) { return countedAlloc(size); }
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    try {
        return countedAlloc(size);
    } catch (const std::bad_alloc&) {
        return nullptr;
    }
}
void operator delete(void* p) noexcept { countedFree(p); }
void operator delete(void* p, std::size_t) noexcept { countedFree(p); }

namespace mr {

std::size_t allocatedBytes() { return g_allocated.load(std::memory_order_relaxed); }

void* allocateZeroed(std::size_t bytes) {
    void* p = std::calloc(1, bytes);
    if (p == nullptr) throw std::bad_alloc();
    g_allocated.fetch_add(malloc_usable_size(p), std::memory_order_relaxed);
    return p;
}

void releaseZeroed(void* p) noexcept { countedFree(p); }

std::size_t residentBytes() {
    std::FILE* f = std::fopen("/proc/self/statm", "r");
    if (f == nullptr) return 0;
    unsigned long total = 0;
    unsigned long resident = 0;
    const int fields = std::fscanf(f, "%lu %lu", &total, &resident);
    std::fclose(f);
    return fields == 2 ? resident * static_cast<std::size_t>(sysconf(_SC_PAGESIZE)) : 0;
}

}  // namespace mr
