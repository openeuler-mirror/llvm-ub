// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <cstddef>
#include <optional>
#include <functional>
#include <cassert>
#include <cstring>

#include "packed.hpp"
#include "thread.hpp"
#include "size.hpp"
#include "data.hpp"
#include "bitset.hpp"
#include "slab.hpp"
#include "cas.hpp"
#include "heap.hpp"
#include "huge.hpp"
#include "recover.hpp"
#include "cache.hpp"
#include "allocator_types.hpp"

namespace uballoc {

// Fallback policy for node-targeted allocation (malloc_on) when the
// requested node cannot serve the allocation — invalid/unrouted node,
// growth failure (MAX_SEGMENTS, quota, provider node down, single-node
// provider), or the v1 head-only owned-list miss. C mirror:
// uballoc_node_fallback_t (uballoc.h). See doc/user_manual.zh.md
// "节点定向分配".
enum class NodeFallback : uint32_t {
    Fail = 0,      // return nullptr
    Local = 1,     // plain malloc (local-node-first)
    AnyNode = 2,   // plain malloc (v1: identical to Local)
};

struct AllocatorContext {
    ThreadId id;
    AllocatorOwned* owned;
    DistributedHelpArray* distributed_help;

    AllocatorContext() : owned(nullptr), distributed_help(nullptr) {}
    AllocatorContext(ThreadId tid, AllocatorOwned* ow, DistributedHelpArray* dh)
        : id(tid), owned(ow), distributed_help(dh) {}

    Version load_version(ThreadId target) {
        if (!distributed_help) return Version();
        return distributed_help->load(id, target);
    }

    void store_version(ThreadId target, Version ver) {
        if (!distributed_help) return;
        distributed_help->store(id, target, ver);
    }

    Version next_version() {
        Version current = load_version(id);
        Version next = current.next();
        store_version(id, next);
        return next;
    }

    DistributedHelpArray* get_distributed_help() { return distributed_help; }
};

template<typename S = void, typename O = void>
struct Allocator {
    DistributedAllocatorShared* distributed_shared;
    ThreadArray<AllocatorOwned>* owned_array;
    AllocatorOwned* owned;
    AllocatorContext context;

    Heap<Small> small;
    Heap<Large> large;
    Huge huge;

    ThreadId thread_id;
    int rank;
    int total_processes;
    size_t num_cores;
    bool initialized;

    Allocator() : distributed_shared(nullptr), owned_array(nullptr), owned(nullptr),
                  context(), small(), large(), huge(),
                  thread_id(ThreadId(0)), rank(0), total_processes(1),
                  num_cores(MAX_NUM_CORES), initialized(false) {}

    void init_distributed(DistributedAllocatorShared* dsh, ThreadArray<AllocatorOwned>* ow,
                          Heap<Small> sm, Heap<Large> lg, Huge h,
                          int rank, int nprocs, size_t ncores) {
        distributed_shared = dsh;
        owned_array = ow;
        small = std::move(sm);
        large = std::move(lg);
        huge = std::move(h);
        this->rank = rank;
        total_processes = nprocs;
        num_cores = ncores;
        initialized = true;
    }

    void focus(ThreadId id) {
        thread_id = id;
        if (owned_array) {
            size_t local_idx = id.get() - rank * num_cores;
            // owned_array is sized MAX_NUM_CORES per rank. Check against
            // MAX_NUM_CORES (not num_cores) — the application may spawn
            // more threads than online cores, and thread ids within the
            // rank's MAX_NUM_CORES block are all valid array indices.
            // Using num_cores (sysconf(_SC_NPROCESSORS_ONLN)) would
            // falsely abort when thread count > core count. (PR #23 P1)
            if (local_idx >= MAX_NUM_CORES) {
                LOG_ERROR("focus: thread id " << id.get()
                          << " outside rank " << rank << " block — local_idx="
                          << local_idx << " >= MAX_NUM_CORES=" << MAX_NUM_CORES);
            }
            owned = &(*owned_array)[ThreadId(local_idx)];
        }
        if (distributed_shared) {
            context = AllocatorContext(id, owned, &distributed_shared->help);
            // Wire help array to Heap<B> so push/pop/free_remote can call
			// update() with do_help.
            small.set_help(context.get_distributed_help());
            large.set_help(context.get_distributed_help());
        }
    }

    void recover() {
        if (owned) {
            recover_allocator(thread_id, small, large, owned->state, context.get_distributed_help());
        }
    }

    static int fast_small_index(size_t size) {
        static constexpr auto table = [] {
            std::array<uint8_t, Small::MAX_SIZE_VAL / 8 + 1> t{};
            for (size_t s = 1; s <= Small::MAX_SIZE_VAL; ++s) {
                t[(s - 1) >> 3] = static_cast<uint8_t>(Small::new_from_size(s)->index());
            }
            return t;
        }();
        if (size == 0 || size > Small::MAX_SIZE_VAL) return -1;
        return table[(size - 1) >> 3];
    }

    __attribute__((always_inline)) void* allocate_fast(size_t size) {
        int ci = fast_small_index(size);
        if (ci < 0) return nullptr;
        return small.cache_malloc(thread_id, Small::from_index(static_cast<size_t>(ci)).value());
    }

    __attribute__((always_inline)) bool free_fast(void* ptr) {
        return small.cache_free(thread_id, ptr, rank);
    }

    void* allocate(size_t size) {
        auto class_ = Small::new_from_size(size);
        if (!class_) {
            return allocate_large(size);
        }

        // Reclaim race retry: pop() returns nullptr when the (idx, block)
        // peeked earlier was invalidated by segment reclaim between the
        // two calls (possible if this thread was preempted). Retry with a
        // fresh peek. Bounded to avoid pathological live-lock.
        for (int retry = 0; retry < 64; ++retry) {
            auto peek_result = small.peek(thread_id, *class_);
            if (!peek_result) return nullptr;

            auto [idx, block] = *peek_result;
            void* ptr = small.pop(thread_id, *class_, idx, block);
            if (ptr) {
                if (owned) owned->state.clear();
                return ptr;
            }
        }
        return nullptr;
    }

    void* allocate_large(size_t size) {
        auto class_ = Large::new_from_size(size);
        if (!class_) {
            return allocate_huge(size);
        }

        // Reclaim race retry (same as allocate() for Small).
        for (int retry = 0; retry < 64; ++retry) {
            auto peek_result = large.peek(thread_id, *class_);
            if (!peek_result) return nullptr;

            auto [idx, block] = *peek_result;
            void* ptr = large.pop(thread_id, *class_, idx, block);
            if (ptr) return ptr;
        }
        return nullptr;
    }

    void* allocate_huge(size_t size) {
        size_t page_size = SIZE_PAGE;
        size_t aligned_size = ((size + page_size - 1) / page_size) * page_size;

        HugeDescriptor desc;
        void* ptr = huge.allocate(thread_id, aligned_size, desc);
        return ptr;
    }

    // Node-targeted allocation (malloc_on, doc/user_manual.zh.md
    // "节点定向分配"). Small/Large: backing-filtered owned lists + node-targeted
    // growth, with a pop-retry loop mirroring allocate()'s reclaim-race handling.
    // Huge (v1.1): node-filtered slot claim + node-targeted segment growth.
    // Fallback applies when the target node cannot satisfy the request.
    void* allocate_on(size_t size, uint32_t node, NodeFallback fallback) {
        auto apply_fallback = [&]() -> void* {
            if (fallback == NodeFallback::Fail) return nullptr;
            return allocate(size);  // Local / AnyNode → plain malloc (v1: same)
        };

        if (node >= MAX_PROCESSES) return apply_fallback();

        auto class_small = Small::new_from_size(size);
        if (class_small) {
            for (int retry = 0; retry < 64; ++retry) {
                auto blk = small.allocate_on(thread_id, *class_small, node);
                if (!blk) return apply_fallback();
                void* ptr = small.pop(thread_id, *class_small, blk->first, blk->second);
                if (ptr) {
                    if (owned) owned->state.clear();
                    return ptr;
                }
                // peeked (slab, block) went stale (reclaim race) — retry
            }
            return apply_fallback();
        }

        auto class_large = Large::new_from_size(size);
        if (class_large) {
            for (int retry = 0; retry < 64; ++retry) {
                auto blk = large.allocate_on(thread_id, *class_large, node);
                if (!blk) return apply_fallback();
                void* ptr = large.pop(thread_id, *class_large, blk->first, blk->second);
                if (ptr) {
                    if (owned) owned->state.clear();
                    return ptr;
                }
            }
            return apply_fallback();
        }

        // Huge (v1.1): node-filtered slot claim + node-targeted growth.
        // No pop-retry loop needed — huge claims are single-CAS, no
        // reclaim race with the owned lists.
        {
            void* ptr = huge.allocate_on(thread_id, size, node);
            if (ptr) return ptr;
        }
        return apply_fallback();
    }

    void free(void* ptr) {
        if (!ptr) return;

        auto small_offset = small.checked_pointer_to_offset(ptr);
        if (small_offset) {
            small.free_offset(thread_id, *small_offset);
            if (owned) owned->state.clear();
            return;
        }

        auto large_offset = large.checked_pointer_to_offset(ptr);
        if (large_offset) {
            large.free_offset(thread_id, *large_offset);
            return;
        }

        auto huge_result = huge.checked_pointer_to_offset(ptr);
        if (huge_result) {
            huge.free_offset(thread_id, huge_result->offset, huge_result->owner_pid);
            return;
        }

        LOG_WARN("Free: pointer not in any bracket range");
    }

    void* realloc(void* old_ptr, size_t new_size) {
        if (!old_ptr) return allocate(new_size);

        size_t old_size = class_size(old_ptr);
        if (old_size >= new_size) return old_ptr;

        void* new_ptr = allocate(new_size);
        if (!new_ptr) return nullptr;

        std::memcpy(new_ptr, old_ptr, old_size);
        free(old_ptr);
        return new_ptr;
    }

    size_t class_size(void* ptr) {
        if (!ptr) return 0;

        auto small_offset = small.checked_pointer_to_offset(ptr);
        if (small_offset) {
            return small.get_class(*small_offset).size();
        }

        auto large_offset = large.checked_pointer_to_offset(ptr);
        if (large_offset) {
            return large.get_class(*large_offset).size();
        }

        auto huge_result = huge.checked_pointer_to_offset(ptr);
        if (huge_result) {
            return huge.class_size_from_offset(huge_result->owner_pid,
                                               huge_result->offset);
        }

        return 0;
    }
};

}
