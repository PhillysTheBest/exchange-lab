// stress/alloc_watch.hpp — replaces global new/delete to record how often, how much and how
// large the program allocates. sim/alloc_counter.hpp only counts; a spike needs the size too.
//
// Include from exactly one translation unit per program. It forwards to malloc, so the
// sanitizers still see every block. POSIX only.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>

namespace px::stress {

inline std::atomic<std::uint64_t> g_allocs{0}, g_bytes{0}, g_largest{0};

inline void* note(void* p, std::size_t n) {
    if (p == nullptr) throw std::bad_alloc();
    g_allocs.fetch_add(1, std::memory_order_relaxed);
    g_bytes.fetch_add(n, std::memory_order_relaxed);
    std::uint64_t seen = g_largest.load(std::memory_order_relaxed);
    while (n > seen && !g_largest.compare_exchange_weak(seen, n, std::memory_order_relaxed)) {}
    return p;
}
inline void* aligned(std::size_t n, std::align_val_t al) {
    const auto a = static_cast<std::size_t>(al);
    return note(std::aligned_alloc(a, (n + a - 1) / a * a), n);
}

} // namespace px::stress

// Not inlined, or GCC sees free() on the result of a new it did not inline and warns.
#define PX_NOINLINE __attribute__((noinline))
PX_NOINLINE void* operator new(std::size_t n) { return px::stress::note(std::malloc(n ? n : 1), n); }
PX_NOINLINE void* operator new[](std::size_t n) { return px::stress::note(std::malloc(n ? n : 1), n); }
PX_NOINLINE void* operator new(std::size_t n, std::align_val_t a) { return px::stress::aligned(n, a); }
PX_NOINLINE void* operator new[](std::size_t n, std::align_val_t a) { return px::stress::aligned(n, a); }
PX_NOINLINE void operator delete(void* p) noexcept { std::free(p); }
PX_NOINLINE void operator delete[](void* p) noexcept { std::free(p); }
PX_NOINLINE void operator delete(void* p, std::size_t) noexcept { std::free(p); }
PX_NOINLINE void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
PX_NOINLINE void operator delete(void* p, std::align_val_t) noexcept { std::free(p); }
PX_NOINLINE void operator delete[](void* p, std::align_val_t) noexcept { std::free(p); }
PX_NOINLINE void operator delete(void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }
PX_NOINLINE void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }
