// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <cstddef>
#include <atomic>
#include <type_traits>

namespace uballoc {

constexpr size_t SIZE_CACHE_LINE = 64;
constexpr size_t SIZE_PAGE = 4096;

constexpr size_t SEGMENT_VA_SIZE = 128ULL * 1024 * 1024;
constexpr size_t MAX_SEGMENTS = 8192;
constexpr size_t HUGE_SLAB_SIZE = 2 * 1024 * 1024;
constexpr size_t HUGE_SLOTS_PER_SEGMENT = SEGMENT_VA_SIZE / HUGE_SLAB_SIZE;
constexpr size_t MAX_HUGE_SLOTS = MAX_SEGMENTS * HUGE_SLOTS_PER_SEGMENT;

using GrowFn = bool(*)();

inline std::atomic<GrowFn>& grow_fn_small() {
    static std::atomic<GrowFn> fn{nullptr};
    return fn;
}
inline std::atomic<GrowFn>& grow_fn_large() {
    static std::atomic<GrowFn> fn{nullptr};
    return fn;
}
inline std::atomic<GrowFn>& grow_fn_huge() {
    static std::atomic<GrowFn> fn{nullptr};
    return fn;
}

// Node-targeted growth (malloc_on): the target node rides the invocation,
// so the winner of the growing_ race grows the requested node's segment
// (no pending-parameter race). See node_targeted_allocation.md §7.
using NodeGrowFn = bool(*)(uint32_t);

inline std::atomic<NodeGrowFn>& grow_fn_small_on() {
    static std::atomic<NodeGrowFn> fn{nullptr};
    return fn;
}
inline std::atomic<NodeGrowFn>& grow_fn_large_on() {
    static std::atomic<NodeGrowFn> fn{nullptr};
    return fn;
}

inline std::atomic<NodeGrowFn>& grow_fn_huge_on() {
    static std::atomic<NodeGrowFn> fn{nullptr};
    return fn;
}

// Backing node of a huge slot (flat slot index within the owning rank's
// huge VA space) -> SegmentDescriptor.provider_node of the segment the
// slot lives in (slot / HUGE_SLOTS_PER_SEGMENT). Injected by
// GlobalAllocator::init(); UINT32_MAX = unknown/unmapped.
//
// Callers MUST pass a flat slot index (any slot within the target segment
// — the function divides by HUGE_SLOTS_PER_SEGMENT internally). Passing a
// SEGMENT index would be divided twice and silently query the wrong
// segment (the PR#28 P1 bug in huge.hpp's scan_and_claim node filter).
using HugeSlotBackingFn = uint32_t(*)(size_t);

inline std::atomic<HugeSlotBackingFn>& huge_slot_backing_node_fn() {
    static std::atomic<HugeSlotBackingFn> fn{nullptr};
    return fn;
}

using CheckRemoteFn = bool(*)();

inline std::atomic<CheckRemoteFn>& check_remote_fn() {
    static std::atomic<CheckRemoteFn> fn{nullptr};
    return fn;
}

using ReclaimFn = void(*)();

inline std::atomic<ReclaimFn>& reclaim_fn_small() {
    static std::atomic<ReclaimFn> fn{nullptr};
    return fn;
}

inline std::atomic<ReclaimFn>& reclaim_fn_large() {
    static std::atomic<ReclaimFn> fn{nullptr};
    return fn;
}

// ReclaimThread wake trigger. Called from heap.hpp free_offset when
// a segment becomes fully idle (live_slab_count drops to 0). This
// is the jemalloc "pac_maybe_wake_bg" pattern: the hot path doesn't
// scan, it just pokes the background thread to re-evaluate its deadline
// and wake from indefinite sleep.
using ReclaimTriggerFn = void(*)();

inline std::atomic<ReclaimTriggerFn>& reclaim_trigger_fn() {
    static std::atomic<ReclaimTriggerFn> fn{nullptr};
    return fn;
}

// Slab metadata cleanup for a dead process. Called from
// DistributedShmBackend::unlink_process_shms (backend layer) to notify
// the GlobalAllocator (global layer) that a process's slab metadata
// (cumulative, local_slices, remote_slices, segment_counts) should be
// cleared. Without this, find_process() can still return the dead pid,
// and freed offsets in that pid's slab range are silently leaked.
using UnlinkProcessFn = void(*)(int);

inline std::atomic<UnlinkProcessFn>& unlink_process_fn() {
    static std::atomic<UnlinkProcessFn> fn{nullptr};
    return fn;
}

enum class AffinityMode : size_t {
    Strict     = 0,
    ReuseFirst = 1,
};

inline std::atomic<size_t>& affinity_mode() {
    static std::atomic<size_t> val{static_cast<size_t>(AffinityMode::Strict)};
    return val;
}

struct ReturnStats {
    size_t segments_live = 0;
    size_t segments_detached = 0;
    size_t segments_returned = 0;
    size_t total_detached_count = 0;
    size_t total_returned_count = 0;
    uint64_t requested_from_os_bytes = 0;
    uint64_t returned_to_os_bytes = 0;
    uint64_t allocated_to_app_bytes = 0;
    uint64_t freed_from_app_bytes = 0;
    double fragmentation_ratio = 0.0;
};

// Global atomic counters for hot-path byte tracking.
// heap.hpp (templated on B=Small/Large) can't access BackendT members,
// so these are global — same pattern as grow_fn_small()/reclaim_fn_small().
inline std::atomic<bool>& reclaim_stats_enabled() {
    static std::atomic<bool> enabled{true};
    return enabled;
}

inline std::atomic<uint64_t>& stats_allocated_to_app() {
    static std::atomic<uint64_t> v{0};
    return v;
}

inline std::atomic<uint64_t>& stats_freed_from_app() {
    static std::atomic<uint64_t> v{0};
    return v;
}

enum class Invalidate { No, Yes };

// AR-24: global CC mode flag. Set by do_lazy_init from config.cc_default_.
// Used by allocator-internal code (bitset, heap, slab) to conditionally
// apply cache maintenance only in CC mode — zero overhead in NC mode.
inline std::atomic<bool>& cc_mode_enabled() {
    static std::atomic<bool> enabled{false};
    return enabled;
}

// AR-25: cache maintenance primitives for the explicit public API
// (uballoc_cache_writeback / uballoc_cache_invalidate). These are ALWAYS
// compiled (not gated by UBALLOC_RECOVER_FLUSH) — the explicit API is the
// only sanctioned path for application-managed cache maintenance on CC
// segments, gated instead by a runtime coherence safety gate (NC segments
// are rejected). RECOVER_FLUSH remains the gate for the recovery path's
// implicit flush() calls (separate concern).
inline void cache_writeback_inner(void* address, size_t size) {
    if (!address || size == 0) return;
    // Align start down to cache line boundary and extend end up, so that
    // [address, address+size) is fully covered even when address is not
    // 64B-aligned or size is not a multiple of 64.
    uintptr_t start = reinterpret_cast<uintptr_t>(address);
    uintptr_t end   = start + size;
    start &= ~(static_cast<uintptr_t>(SIZE_CACHE_LINE) - 1);
    end    = (end + SIZE_CACHE_LINE - 1) & ~(static_cast<uintptr_t>(SIZE_CACHE_LINE) - 1);
    for (uintptr_t addr = start; addr < end; addr += SIZE_CACHE_LINE) {
        void* line = reinterpret_cast<void*>(addr);
#ifdef __aarch64__
        asm volatile("dc cvac, %0" : : "r" (line) : "memory");
#endif
    }
#ifdef __aarch64__
    asm volatile("dsb sy" : : : "memory");
#endif
}

inline void cache_invalidate_inner(void* address, size_t size) {
    if (!address || size == 0) return;
    // Align start down and end up — same rationale as cache_writeback_inner.
    uintptr_t start = reinterpret_cast<uintptr_t>(address);
    uintptr_t end   = start + size;
    start &= ~(static_cast<uintptr_t>(SIZE_CACHE_LINE) - 1);
    end    = (end + SIZE_CACHE_LINE - 1) & ~(static_cast<uintptr_t>(SIZE_CACHE_LINE) - 1);
    for (uintptr_t addr = start; addr < end; addr += SIZE_CACHE_LINE) {
        void* line = reinterpret_cast<void*>(addr);
#ifdef __aarch64__
        asm volatile("dc civac, %0" : : "r" (line) : "memory");
#endif
    }
#ifdef __aarch64__
    asm volatile("dsb sy" : : : "memory");
#endif
}

inline void flush(void* address, size_t size, Invalidate invalidate) {
    (void)address; (void)size; (void)invalidate;
#ifdef UBALLOC_RECOVER_FLUSH
    for (size_t offset = 0; offset < size; offset += SIZE_CACHE_LINE) {
        void* line = static_cast<char*>(address) + offset;
        
#ifdef __aarch64__
        if (invalidate == Invalidate::Yes) {
            asm volatile("dc civac, %0" : : "r" (line) : "memory");
        } else {
            asm volatile("dc cvac, %0" : : "r" (line) : "memory");
        }
#endif
    }
    
#ifdef __aarch64__
    asm volatile("dsb sy" : : : "memory");
#endif
#endif
}

inline void fence() {
#ifdef UBALLOC_RECOVER_FLUSH
#ifdef __aarch64__
    asm volatile("dmb sy" : : : "memory");
#endif
#endif
}

template<typename T>
inline void flush(T* address, Invalidate invalidate) {
    flush(address, sizeof(T), invalidate);
}

inline void cache_line_clean(void* address) {
#ifdef __aarch64__
    asm volatile("dc cvac, %0" : : "r" (address) : "memory");
#endif
}

inline void cache_line_clean_and_invalidate(void* address) {
#ifdef __aarch64__
    asm volatile("dc civac, %0" : : "r" (address) : "memory");
#endif
}

inline void cache_line_clean_to_poc(void* address) {
#ifdef __aarch64__
    asm volatile("dc cvac, %0" : : "r" (address) : "memory");
#endif
}

inline void data_sync_barrier() {
#ifdef __aarch64__
    asm volatile("dsb sy" : : : "memory");
#endif
}

inline void data_memory_barrier() {
#ifdef __aarch64__
    asm volatile("dmb sy" : : : "memory");
#endif
}

}
