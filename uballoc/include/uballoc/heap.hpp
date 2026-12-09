// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <cstddef>
#include <atomic>
#include <optional>
#include <cassert>
#include <vector>
#include <algorithm>
#include <set>
#include <memory>

#include "packed.hpp"
#include "thread.hpp"
#include "size.hpp"
#include "data.hpp"
#include "bitset.hpp"
#include "slab.hpp"
#include "cas.hpp"
#include "cache.hpp"
#include "stat.hpp"
#include "log.hpp"
#include "segment.hpp"
#include "reclaim_mode.hpp"
#include <chrono>

struct RecoverState;

#include "recover.hpp"

namespace uballoc {

inline std::atomic<size_t>& count_cache_slab() {
    static std::atomic<size_t> val{0};
    return val;
}

inline std::atomic<size_t>& batch_global_push() {
    static std::atomic<size_t> val{1};
    return val;
}

inline std::atomic<size_t>& batch_bump_pop();

// Slab backing-node lookup: slab index -> logical node index of the
// segment's physical backing (SegmentDescriptor.provider_node). Injected
// by GlobalAllocator at init (the backend owns the segment directories);
// null outside a distributed heap — callers treat that as "unknown".
//
// Invariant (node_targeted_allocation.md §3): "where does this memory
// physically live" is answered ONLY by this lookup — never by the owning
// rank's node (rank-ownership is orthogonal to node-backing).
template<typename B>
inline std::atomic<uint32_t(*)(SlabIndex<B>)>& slab_backing_node_fn() {
    static std::atomic<uint32_t(*)(SlabIndex<B>)> fn{nullptr};
    return fn;
}

template<typename B>
struct HeapShared {
    SlabStackGlobal<B> free;
    std::atomic<uint64_t> bump_raw;
    SlabStackGlobal<B>* cross_free_ptrs_[MAX_PROCESSES];
    int total_processes_;
    int rank_;
    size_t bump_start_;
    std::atomic<size_t> bump_end_atomic_;
    std::atomic<uint32_t> growing_;
    std::atomic<uint32_t> segment_count_;
    char _pad[40];

    HeapShared() : total_processes_(1), rank_(0), bump_start_(0),
                   bump_end_atomic_(0), growing_(0), segment_count_(1) {
        for (int i = 0; i < MAX_PROCESSES; ++i) {
            cross_free_ptrs_[i] = nullptr;
        }
    }

    void set_cross_free(int pid, SlabStackGlobal<B>* ptr) {
        cross_free_ptrs_[pid] = ptr;
    }

    void set_bump_bounds(size_t start, size_t end) {
        bump_start_ = start;
        bump_end_atomic_.store(end, std::memory_order_release);
    }

    std::optional<SlabIndex<B>> bump_load() {
        uint64_t raw = bump_raw.load(std::memory_order_relaxed);
        if (raw == 0) return std::nullopt;
        return SlabIndex<B>::unpack(raw);
    }

    void bump_store(std::optional<SlabIndex<B>> idx) {
        bump_raw.store(idx ? idx->internal() : 0, std::memory_order_relaxed);
    }

    void init_bump() {
        bump_raw.store(SlabIndex<B>(bump_start_).internal(), std::memory_order_relaxed);
    }

    void init_growth(uint32_t seg_count) {
        growing_.store(0, std::memory_order_relaxed);
        segment_count_.store(seg_count, std::memory_order_relaxed);
    }

    bool detect_bump(ThreadId id, Version version) {
        uint64_t raw = bump_raw.load(std::memory_order_acquire);
        auto state = CasState<std::optional<SlabIndex<B>>>::unpack(raw);
        return state.id && *state.id == id && state.version == version;
    }

    bool detect_global(ThreadId id, Version version) {
        return free.head.detect(id, version);
    }

    std::optional<SlabIndex<B>> pop(ThreadId id, Slab<B>& slabs,
                                     bool allow_cross_process = true,
                                     DistributedHelpArray* help = nullptr) {
        if (!free.is_empty(id)) {
            return free.pop(id, slabs, help);
        }

        if (!allow_cross_process) return std::nullopt;

        for (int j = 0; j < total_processes_; ++j) {
            if (j == rank_ || !cross_free_ptrs_[j]) continue;
            if (!cross_free_ptrs_[j]->is_empty(id)) {
                auto result = cross_free_ptrs_[j]->pop(id, slabs, help);
                if (result) return result;
            }
        }

        return std::nullopt;
    }

    void push(ThreadId id, Slab<B>& slabs, SlabIndex<B> head, SlabIndex<B> tail,
              DistributedHelpArray* help = nullptr) {
        free.push(id, slabs, head, tail, help);
    }

    struct BumpRange {
        SlabIndex<B> start;
        SlabIndex<B> end;
    };

    std::optional<BumpRange> bump([[maybe_unused]] ThreadId id, [[maybe_unused]] Version version, size_t slab_capacity) {
        (void)slab_capacity;
        uint32_t batch = batch_bump_pop().load(std::memory_order_relaxed);

        uint64_t old_raw = bump_raw.fetch_add(batch, std::memory_order_acq_rel);
        SlabIndex<B> start = SlabIndex<B>::unpack(old_raw);
        SlabIndex<B> end = start.unchecked_add(batch);

        size_t effective_end = bump_end_atomic_.load(std::memory_order_acquire);
        if (end.get() > effective_end) return std::nullopt;

        return BumpRange{start, end};
    }

    bool try_grow(GrowFn fn) {
        uint32_t state = growing_.load(std::memory_order_acquire);
        if (state == 2) return false;

        uint32_t expected = 0;
        if (growing_.compare_exchange_strong(expected, 1,
                std::memory_order_acq_rel, std::memory_order_acquire)) {
            bool success = fn && fn();
            growing_.store(success ? 0u : 2u, std::memory_order_release);
            return success;
        } else {
            while (growing_.load(std::memory_order_acquire) == 1) {
                __asm__ __volatile__("" ::: "memory");
            }
            return growing_.load(std::memory_order_acquire) == 0;
        }
    }

    // Node-aware growth (malloc_on). Same protocol as try_grow, with two
    // differences: the target node rides the invocation (the winner of the
    // growing_ race grows the requested node's segment — no pending-
    // parameter race), and a LOSER of the race returns false — the winner
    // may have grown a different node's (or a plain local) segment, so the
    // caller cannot assume its node's capacity appeared. Retry or fall back.
    //
    // Unlike try_grow, a failed invocation NEVER latches growing_=2: the
    // failure modes here are per-request (unroutable node, quota, provider
    // down) and the caller applies its own fallback — latching would
    // poison plain growth for the whole rank. grow_segment's failure paths
    // leave clean state (no segments_ push, no frontier move).
    bool try_grow_node(NodeGrowFn fn, uint32_t node) {
        uint32_t state = growing_.load(std::memory_order_acquire);
        if (state == 2) return false;

        uint32_t expected = 0;
        if (growing_.compare_exchange_strong(expected, 1,
                std::memory_order_acq_rel, std::memory_order_acquire)) {
            bool success = fn && fn(node);
            growing_.store(0u, std::memory_order_release);
            return success;
        }
        return false;  // lost the race — do not assume our node grew
    }
};

template<typename B, size_t Count>
struct SizeArray {
    std::array<SlabStackLocal<B>, Count> inner;

    SlabStackLocal<B>& operator[](B class_) {
        return inner[class_.index()];
    }

    const SlabStackLocal<B>& operator[](B class_) const {
        return inner[class_.index()];
    }

    auto iter() {
        return inner;
    }
};

template<typename B>
struct HeapOwned {
    SlabStackLocal<B> unsized;
    SizeArray<B, B::COUNT> sized;
    RecoverState state;

    void clear() {
        unsized.set(std::nullopt, 0);
        for (size_t i = 0; i < B::COUNT; ++i) {
            sized.inner[i].set(std::nullopt, 0);
        }
        state.clear();
    }

    bool is_valid(ThreadId id, Slab<B>& slabs) {
        std::set<uint32_t> seen;

        if (!unsized.is_valid(slabs)) return false;

        for (auto idx : unsized.trace(slabs)) {
            if (seen.count(idx.get())) return false;
            seen.insert(idx.get());

            auto owner = slabs.local(idx).get_owner();
            if (!owner || *owner != id) return false;
        }

        for (size_t i = 0; i < B::COUNT; ++i) {
            auto class_ = B::from_index(i);
            if (class_ && !class_->is_zero()) {
                if (!sized[*class_].is_valid(slabs)) return false;

                for (auto idx : sized[*class_].trace(slabs)) {
                    if (seen.count(idx.get())) return false;
                    seen.insert(idx.get());

                    auto& local = slabs.local(idx);
                    if (local.free.is_empty()) return false;
                    if (local.class_.load(std::memory_order_relaxed) != i) return false;

                    auto owner = local.get_owner();
                    if (!owner || *owner != id) return false;
                }
            }
        }

        return true;
    }

    bool unsized_to_sized(ThreadId id, RecoverState& state, Slab<B>& slabs, B class_) {
        auto idx = unsized.peek();
        if (!idx) return false;

        LOG_INFO("Transfer: " << idx->get() << " from unsized to sized (" << class_.size() << ")");

        // Record state before risky operations.
        // disc 0 = UnsizedToSized, data = idx(32) | class_index(8)<<32
#ifdef UBALLOC_RECOVER_CAS
        if constexpr (std::is_same_v<B, Small>) {
            state.store_small(0x10, idx->internal() |
                           (static_cast<uint64_t>(class_.index()) << 32));
        } else if constexpr (std::is_same_v<B, Large>) {
            state.store_large(0x10, idx->internal() |
                           (static_cast<uint64_t>(class_.index()) << 32));
        }
#endif

        SlabLocal<B>& local = slabs.local(*idx);

        uint32_t unsized_next = local.next.load(std::memory_order_relaxed);

        local.class_.store(class_.index(), std::memory_order_relaxed);
        local.free.fill(class_.count());

        flush(&local, Invalidate::No);

        sized[class_].push(slabs, *idx);

        auto& remote = slabs.remote(*idx);
        remote.raw_.store(CasState<Remote>::pack(CasState<Remote>{std::optional<ThreadId>(id), Version(), Remote{static_cast<uint16_t>(class_.count())}}), std::memory_order_relaxed);

        unsized.set((unsized_next > 0) ? std::optional<SlabIndex<B>>(SlabIndex<B>::unpack(unsized_next)) : std::nullopt, unsized.len() - 1);

#ifdef UBALLOC_RECOVER_CAS
        state.clear();
#endif
        return true;
    }

    void sized_to_unsized([[maybe_unused]] ThreadId id, Slab<B>& slabs, B class_, SlabIndex<B> index) {
        uint32_t next = slabs.local(index).next.load(std::memory_order_relaxed);

        auto peek = sized[class_].peek();
        if (peek && *peek == index) {
            sized[class_].set((next > 0) ? std::optional<SlabIndex<B>>(SlabIndex<B>::unpack(next)) : std::nullopt, sized[class_].len() - 1);
        } else {
            auto walk = peek;
            while (walk) {
                auto& local = slabs.local(*walk);
                uint32_t walk_next = local.next.load(std::memory_order_relaxed);
                if (walk_next == index.internal()) {
                    local.next.store(next, std::memory_order_relaxed);
                    flush(&local, Invalidate::No);
                    break;
                }
                walk = (walk_next > 0) ? std::optional<SlabIndex<B>>(SlabIndex<B>::unpack(walk_next)) : std::nullopt;
            }
        }

        unsized.push(slabs, index);
    }
};

template<typename B>
SlabLocal<B>* cache_slab_header(const Data<B>& data, const void* ptr, int pid, Slab<B>& slabs,
                                const uint64_t* magic, uint32_t* block) {
    uint64_t off = reinterpret_cast<uintptr_t>(ptr) - reinterpret_cast<uintptr_t>(data.region_start());
    uint64_t va = data.segment_va_size();
    if (va == 0 || (va & (va - 1)) != 0 ||
        off >= static_cast<uint64_t>(MAX_SEGMENTS) * va) {
        return nullptr;
    }
    unsigned shift = static_cast<unsigned>(__builtin_ctzll(va));
    uint64_t seg = off >> shift;
    uint64_t within = off & (va - 1);
    if (within < data.data_offset()) return nullptr;
    uint64_t slab_local = (within - data.data_offset()) / B::SLAB_SIZE;
    if (slab_local >= data.slabs_per_segment()) return nullptr;
    auto& slice = slabs.local_slices[pid][seg];
    if (slice.base_ == nullptr) return nullptr;
    SlabLocal<B>* hdr = &slice[SlabIndex<B>(static_cast<uint32_t>(slab_local))];
    uint8_t ci = hdr->class_.load(std::memory_order_relaxed);
    if (ci >= B::COUNT) return nullptr;
    uint64_t in_slab = (within - data.data_offset()) & (B::SLAB_SIZE - 1);
    *block = static_cast<uint32_t>(static_cast<uint64_t>(
        (static_cast<__uint128_t>(in_slab) * magic[ci]) >> 52));
    return hdr;
}

template<typename B>
struct Heap {
    HeapShared<B>* shared;
    HeapOwned<B>* owned;
    Slab<B>* slabs;
    Data<B>* data;
    std::unique_ptr<stat::thread::Recorder<B>> stat_recorder;
    // Help array pointer for detectable CAS.
    // Set during init_distributed via set_help(). Null in non-distributed
    // or pre-init Heap. Used by push/pop/free_remote to call update()
    // which feeds the HelpArray (observer recording) and bumps version.
    DistributedHelpArray* help_;

    void cache_init_magic() {
        for (size_t i = 0; i < B::COUNT; ++i) {
            cache_magic[i] = (1ULL << 52) / B::from_index(i)->size() + 1;
        }
    }

    Heap() : shared(nullptr), owned(nullptr), slabs(nullptr), data(nullptr),
             stat_recorder(std::make_unique<stat::thread::Recorder<B>>()),
             help_(nullptr) { cache_init_magic(); }
    Heap(HeapShared<B>* sh, HeapOwned<B>* ow, Slab<B>* sl, Data<B>* dt)
        : shared(sh), owned(ow), slabs(sl), data(dt),
          stat_recorder(std::make_unique<stat::thread::Recorder<B>>()),
          help_(nullptr) { cache_init_magic(); }
    Heap(Heap&& other) noexcept
        : shared(other.shared), owned(other.owned), slabs(other.slabs),
          data(other.data), stat_recorder(std::move(other.stat_recorder)),
          help_(other.help_) {
        other.shared = nullptr;
        other.owned = nullptr;
        other.slabs = nullptr;
        other.data = nullptr;
        other.help_ = nullptr;
    }
    Heap& operator=(Heap&& other) noexcept {
        shared = other.shared;
        owned = other.owned;
        slabs = other.slabs;
        data = other.data;
        stat_recorder = std::move(other.stat_recorder);
        help_ = other.help_;
        other.shared = nullptr;
        other.owned = nullptr;
        other.slabs = nullptr;
        other.data = nullptr;
        other.help_ = nullptr;
        return *this;
    }

    void set_help(DistributedHelpArray* h) { help_ = h; }

    // Logical node index of the physical backing of idx's segment
    // (UINT32_MAX = unknown: non-distributed heap, unregistered segment,
    // or lookup not injected).
    uint32_t slab_backing_node(SlabIndex<B> idx) {
        auto fn = slab_backing_node_fn<B>().load(std::memory_order_acquire);
        if (!fn) return UINT32_MAX;
        return fn(idx);
    }

    // Node-targeted growth (malloc_on v1, node_targeted_allocation.md §7):
    // grow a segment with provider={node}; the frontier-forward drain in
    // grow_segment leaves the bump frontier inside the freshly grown
    // (node-backed) segment, so the bump below lands in it. The final
    // backing verification guards the rare race where a concurrent plain
    // growth reset the frontier into a local-backed segment between our
    // growing_ release and the bump — on mismatch the slab stays validly
    // owned (plain malloc reuses it) and we report failure so the caller
    // applies its fallback.
    bool grow_on(ThreadId id, uint32_t node) {
        NodeGrowFn fn = nullptr;
        if constexpr (std::is_same_v<B, Small>) {
            fn = grow_fn_small_on().load(std::memory_order_acquire);
        } else if constexpr (std::is_same_v<B, Large>) {
            fn = grow_fn_large_on().load(std::memory_order_acquire);
        } else {
            return false;  // Huge: no node targeting in v1
        }
        if (!fn) return false;
        if (!shared->try_grow_node(fn, node)) return false;

        auto range = shared->bump(id, Version(), data->slab_capacity_);
        if (!range) return false;

        uint32_t batch = batch_bump_pop().load(std::memory_order_relaxed);
        slabs->link(id, range->start, range->end, std::nullopt);
        // Before overwriting unsized, return any existing unsized slabs to
        // the global free stack. allocate_on step (a) leaves foreign-backed
        // unsized slabs in place when their head doesn't match `node`;
        // overwriting unsized here would orphan them (still owner-marked
        // but unreferenced by any list → permanent leak). Pushing the chain
        // to the global free stack keeps them allocatable by plain malloc
        // (which is node-agnostic). The bump above already reserved a fresh
        // range for the new node-backed segment.
        if (auto u = owned->unsized.peek()) {
            auto chain = owned->unsized.trace(*slabs);
            if (!chain.empty()) {
                shared->push(id, *slabs, chain.front(), chain.back(), help_);
            }
            owned->unsized.set(std::nullopt, 0);
        }
        owned->unsized.set(range->start, batch);
        return slab_backing_node(range->start) == node;
    }

    // malloc_on v1 allocation path (node_targeted_allocation.md §5):
    // (a) convert the owned unsized head when it is node-backed,
    // (b) serve from the owned sized head when it is node-backed,
    // (c) node-targeted growth, then (b) again over the seeded slab.
    // Head-only in v1. Returns the (slab, block) to pop, or nullopt — the
    // caller applies its NodeFallback policy.
    std::optional<std::pair<SlabIndex<B>, Bit>> allocate_on(ThreadId id, B class_,
                                                            uint32_t node) {
        // (a) unsized head with matching backing → convert to class_
        auto u = owned->unsized.peek();
        if (u && slab_backing_node(*u) == node) {
            owned->unsized_to_sized(id, owned->state, *slabs, class_);
        }
        // (b) sized head with matching backing?
        auto idx = owned->sized[class_].peek();
        if (!idx || slab_backing_node(*idx) != node) {
            // (c) node-targeted growth, then re-seed and re-check
            if (!grow_on(id, node)) return std::nullopt;
            owned->unsized_to_sized(id, owned->state, *slabs, class_);
            idx = owned->sized[class_].peek();
            if (!idx || slab_backing_node(*idx) != node) return std::nullopt;
        }
        // Full peek (reclaim-stale retry) over the matching head.
        return peek(id, class_, &node);
    }


#ifdef UBALLOC_RECOVER_CAS
    // Dispatch to store_small or store_large based on bracket type B.
    // Small uses discriminant 0x10 series, Large uses 0x20 series.
    void store_state(RecoverState& state, uint8_t disc, uint64_t data) {
        if constexpr (std::is_same_v<B, Small>) {
            state.store_small(disc, data);
        } else if constexpr (std::is_same_v<B, Large>) {
            state.store_large(disc, data);
        }
    }
#endif

    std::optional<Offset<B>> checked_pointer_to_offset(void* ptr) {
        return data->checked_pointer_to_offset(ptr);
    }

    B get_class(Offset<B> offset) {
        SlabIndex<B> idx = data->into_index(offset);
        uint8_t c = slabs->local(idx).class_.load(std::memory_order_relaxed);
        auto result = B::from_index(c);
        return result ? *result : B();
    }

    void* pop(ThreadId id, B class_, SlabIndex<B> idx, Bit block) {
        SlabLocal<B>& local = slabs->local(idx);

        // Reclaim safety (see delete_segment race analysis): (idx, block)
        // may be stale if the segment was reclaimed between peek() and
        // pop() — the caller may even have been preempted in between.
        //   - Old device content (fault-handler rescued): detached==1.
        //   - Anon zero-page window: detached==0 but the bit is cleared.
        // Either way the slab is being reclaimed → return nullptr and let
        // the caller retry peek() with a fresh slab.
        if (local.detached.load(std::memory_order_acquire) != 0) return nullptr;
        if ((local.free.dense[block.row] & (1ULL << block.col)) == 0) return nullptr;

        stat_recorder->record(id, stat::thread::EventType::Allocate, class_.size(), class_);

        // Track bytes allocated to app
        if (uballoc::reclaim_stats_enabled().load(std::memory_order_relaxed)) {
            uballoc::add_app_bytes_allocated(id.get(), class_.size());
        }

        assert((local.free.dense[block.row] & (1ULL << block.col)) != 0);

#ifdef UBALLOC_RECOVER_CAS
        // disc 5 = SizedToApplication
        // data = idx(32) | Bit::pack(block)(12)<<32
        store_state(owned->state, 0x15, idx.internal() |
            (Bit::pack(block) << 32));
#endif

        size_t count_before = local.free.len();
        local.free.unset(block);

        if (count_before == class_.count()) {
            SegmentHeader* hdr = slab_segment_header(*slabs, idx);
            if (hdr) {
                uint32_t prev = hdr->live_slab_count.fetch_add(1, std::memory_order_acq_rel);
                if (prev == 0) {
                    hdr->free_since_ns.store(0, std::memory_order_release);
                }
            }
        }

        if (local.free.is_empty()) {
            owned->sized[class_].pop(*slabs);
            detach(id, class_, idx);
        }

        auto offset_opt = data->from_block(class_, idx, block);
        if (!offset_opt) return nullptr;
        return data->template offset_to_pointer<char>(*offset_opt);
    }

    // require_node (malloc_on): when set, peek only serves the current
    // sized[class] head if its slab's segment backing matches *require_node,
    // and never falls back to plain allocate() when the sized stack is
    // empty — the caller (allocate_on) owns the fallback policy.
    std::optional<std::pair<SlabIndex<B>, Bit>> peek(ThreadId id, B class_,
                                                     const uint32_t* require_node = nullptr) {
        while (true) {
            auto idx = owned->sized[class_].peek();
            if (!idx) {
                if (require_node) return std::nullopt;
                idx = allocate(id, class_);
                if (!idx) return std::nullopt;
            }
            if (require_node && slab_backing_node(*idx) != *require_node) {
                // Head slab is foreign-backed; v1 is head-only (no deep
                // walk of the owned stack — see node_targeted_allocation.md
                // §4, v1.5 is the deferred deep scan).
                return std::nullopt;
            }

            SlabLocal<B>& local = slabs->local(*idx);
            // Reclaim safety (see delete_segment race analysis):
            //  - detached==1: segment was reclaimed; purge stale head, retry
            //  - detached==0 but the peeked free-bit is not set: transient
            //    zero-page window of a segment being reclaimed (anon remap
            //    happened, detached=1 store not yet observed) — treat as
            //    stale, purge, retry. For a healthy slab the bit from
            //    peek_unchecked is always set, so this never misfires.
            if (local.detached.load(std::memory_order_acquire) != 0 ||
                (local.free.dense[local.free.peek_unchecked().row] &
                 (1ULL << local.free.peek_unchecked().col)) == 0) {
                owned->sized[class_].pop(*slabs);  // purge stale head
                continue;
            }
            Bit block = local.free.peek_unchecked();
            return std::make_pair(*idx, block);
        }
    }

    std::optional<SlabIndex<B>> allocate(ThreadId id, B class_) {
        if (class_.is_zero()) return std::nullopt;

        if (reclaim_mode() == ReclaimMode::SYNC) {
            if constexpr (std::is_same_v<B, Small>) {
                auto fn = reclaim_fn_small().load(std::memory_order_acquire);
                if (fn) fn();
            } else if constexpr (std::is_same_v<B, Large>) {
                auto fn = reclaim_fn_large().load(std::memory_order_acquire);
                if (fn) fn();
            }
        }

        if (owned->unsized_to_sized(id, owned->state, *slabs, class_)) {
            stat_recorder->record(id, stat::thread::EventType::UnsizedToSized, 0, class_);
            return owned->sized[class_].peek();
        }

        bool reuse_first = (affinity_mode().load(std::memory_order_acquire) ==
                            static_cast<size_t>(AffinityMode::ReuseFirst));

#ifdef UBALLOC_RECOVER_CAS
        // disc 1 = GlobalToUnsized — store after pop succeeds so we
        // have the actual slab index. Version comes from help array.
        // (Stored before the risky steal/push steps that follow.)
#endif

        auto global_idx = shared->pop(id, *slabs,
                                      /*allow_cross_process=*/reuse_first,
                                      help_);
        if (global_idx) {
            stat_recorder->record(id, stat::thread::EventType::GlobalToUnsized);
            LOG_INFO("Transfer: " << global_idx->get() << " from global to unsized");

#ifdef UBALLOC_RECOVER_CAS
            {
                Version ver = Version();
                if (help_) ver = help_->load(id, id);
                store_state(owned->state, 0x11,
                    global_idx->internal() |
                    (static_cast<uint64_t>(ver.value_) << 32));
            }
#endif

            slabs->local(*global_idx).steal(id);
            owned->unsized.push(*slabs, *global_idx);
        } else {
            auto range = shared->bump(id, Version(), data->slab_capacity_);
            if (!range) {
                auto check_fn = check_remote_fn().load(std::memory_order_acquire);
                if (check_fn) check_fn();

                GrowFn fn = nullptr;
                if constexpr (std::is_same_v<B, Small>) fn = grow_fn_small().load(std::memory_order_acquire);
                else if constexpr (std::is_same_v<B, Large>) fn = grow_fn_large().load(std::memory_order_acquire);
                if (fn && shared->try_grow(fn)) {
                    range = shared->bump(id, Version(), data->slab_capacity_);
                }
            }

            if (!range && !reuse_first) {
                global_idx = shared->pop(id, *slabs,
                                         /*allow_cross_process=*/true,
                                         help_);
                if (global_idx) {
                    stat_recorder->record(id, stat::thread::EventType::GlobalToUnsized);
                    LOG_INFO("Transfer: " << global_idx->get()
                             << " from global to unsized (borrow after growth)");

                    slabs->local(*global_idx).steal(id);
                    owned->unsized.push(*slabs, *global_idx);
                }
            }

            if (!range && !global_idx) return std::nullopt;

            if (range) {
                stat_recorder->record(id, stat::thread::EventType::Bump);
                LOG_INFO("Transfer: " << range->start.get() << ".." << range->end.get() << " from bump to unsized");

#ifdef UBALLOC_RECOVER_CAS
                // disc 2 = BumpToUnsized — store start index + version
                {
                    Version ver = Version();
                    if (help_) ver = help_->load(id, id);
                    store_state(owned->state, 0x12,
                        range->start.internal() |
                        (static_cast<uint64_t>(ver.value_) << 32));
                }
#endif

                uint32_t batch = batch_bump_pop().load(std::memory_order_relaxed);
                slabs->link(id, range->start, range->end, std::nullopt);
                owned->unsized.set(range->start, batch);
            }

#ifdef UBALLOC_RECOVER_CAS
            owned->state.clear();  // GlobalToUnsized / BumpToUnsized complete
#endif
        }

        owned->unsized_to_sized(id, owned->state, *slabs, class_);
        stat_recorder->record(id, stat::thread::EventType::UnsizedToSized, 0, class_);

        return owned->sized[class_].peek();
    }

    void detach(ThreadId id, B class_, SlabIndex<B> idx) {
        stat_recorder->record(id, stat::thread::EventType::Detach, 0, class_);

#ifdef UBALLOC_RECOVER_CAS
        // disc 8 = Detach, data = idx(32) | ver(16)<<32
        {
            Version ver = Version();
            if (help_) ver = help_->load(id, id);
            store_state(owned->state, 0x18,
                idx.internal() |
                (static_cast<uint64_t>(ver.value_) << 32));
        }
#endif

        auto& remote = slabs->remote(idx);
        uint64_t remote_raw = remote.raw_.load(std::memory_order_relaxed);
        auto meta = CasState<Remote>::unpack(remote_raw);

        if (meta.inner.free < class_.count()) {
            stat_recorder->record(id, stat::thread::EventType::Disown, 0, class_);
            LOG_INFO("Transfer: disown " << idx.get() << " (" << class_.size() << ")");

            auto& local = slabs->local(idx);
            local.disown(id);
        } else {
            LOG_INFO("Transfer: detach " << idx.get() << " (" << class_.size() << ")");
        }
    }

    void attach(ThreadId id, B class_, SlabIndex<B> idx) {
        stat_recorder->record(id, stat::thread::EventType::Attach, 0, class_);
        LOG_INFO("Transfer: attach " << idx.get() << " (" << class_.size() << ")");

        owned->sized[class_].push(*slabs, idx);
    }

    static constexpr uint32_t CACHE_CAP = 56;

    struct Cache {
        void* freelist[CACHE_CAP];
        uint64_t bits;
        char* row_base;
        SlabLocal<B>* hdr;
        uint32_t idx;
        uint32_t nfree;
        uint64_t stride;
        char* slab_start;
        uint64_t slab_span;
        Cache() : bits(0), row_base(nullptr), hdr(nullptr), idx(0), nfree(0), stride(0),
                  slab_start(nullptr), slab_span(0) {}
    };
    std::array<Cache, B::COUNT> cache;
    uint32_t cache_last = 0;
    std::array<uint64_t, B::COUNT> cache_magic;

    // Page -> slab map (direct mapped). Every small block of a page
    // belongs to the same slab, so the size class of a pointer is found
    // with one load.
    struct PageEntry { uintptr_t page; uint64_t b0; SlabLocal<B>* hdr; uint32_t ci; };
    std::array<PageEntry, 512> cache_pages;

    __attribute__((always_inline)) SlabLocal<B>* cache_page_lookup(const void* ptr, uint32_t* ci,
                                                                 uint64_t* b0) {
        uintptr_t page = reinterpret_cast<uintptr_t>(ptr) >> 12;
        const PageEntry& e = cache_pages[page & 511];
        if (e.page != page || e.hdr->class_.load(std::memory_order_relaxed) != e.ci) {
            return nullptr;
        }
        *ci = e.ci;
        *b0 = e.b0;
        return e.hdr;
    }

    void cache_page_fill(uint64_t b0, SlabLocal<B>* hdr, uint32_t ci) {
        for (uint64_t pg = 0; pg < B::SLAB_SIZE / 4096; ++pg) {
            cache_pages[((b0 >> 12) + pg) & 511] =
                PageEntry{(b0 >> 12) + pg, b0, hdr, ci};
        }
    }

    // Slab header, size class and block index of a pointer into this
    // process's small data region; nullptr otherwise.
    __attribute__((always_inline)) SlabLocal<B>* cache_locate(const void* ptr, int pid,
                                                             uint32_t* ci, uint32_t* block) {
        uint64_t b0 = 0;
        SlabLocal<B>* hdr = cache_page_lookup(ptr, ci, &b0);
        if (!hdr) {
            hdr = cache_slab_header(*data, ptr, pid, *slabs, cache_magic.data(), block);
            if (!hdr) return nullptr;
            *ci = hdr->class_.load(std::memory_order_relaxed);
            cache_page_fill(reinterpret_cast<uintptr_t>(ptr) & ~uintptr_t(4095), hdr, *ci);
            return hdr;
        }
        *block = static_cast<uint32_t>(static_cast<uint64_t>(
            (static_cast<__uint128_t>(reinterpret_cast<uintptr_t>(ptr) - b0) * cache_magic[*ci]) >> 52));
        return hdr;
    }

    // Return cached blocks to their slabs: own slabs get the bit set
    // directly, anything else goes through the regular free path.
    __attribute__((noinline)) void cache_flush(ThreadId id, Cache& c, int pid) {
        uint32_t n = c.nfree;
        c.nfree = 0;
        for (uint32_t i = 0; i < n; ++i) {
            void* ptr = c.freelist[i];
            uint32_t block = 0, ci32 = 0;
            SlabLocal<B>* hdr = cache_locate(ptr, pid, &ci32, &block);
            if (hdr) {
                uint8_t ci = static_cast<uint8_t>(ci32);
                size_t count = hdr->free.count;
                if (hdr->owner.load(std::memory_order_relaxed) == id.internal() &&
                    hdr->detached.load(std::memory_order_acquire) == 0 &&
                    count != 0 && count + 1 < B::from_index(ci)->count()) {
                    Bit bit = Bit::from_loose(static_cast<uint16_t>(block));
                    hdr->free.dense[bit.row] |= 1ULL << bit.col;
                    hdr->free.sparse |= 1ULL << bit.row;
                    hdr->free.count = count + 1;
                    continue;
                }
            }
            free_offset(id, data->unchecked_pointer_to_offset(ptr));
        }
    }

    __attribute__((noinline)) void* cache_refill(ThreadId id, B class_, Cache& c) {
        auto idx = owned->sized[class_].peek();
        if (!idx) return nullptr;
        SlabLocal<B>& local = slabs->local(*idx);
        if (local.detached.load(std::memory_order_acquire) != 0) return nullptr;

        uint64_t sparse = local.free.sparse;
        if (sparse == 0) return nullptr;
        unsigned row = static_cast<unsigned>(__builtin_ctzll(sparse));
        uint64_t bits = local.free.dense[row];
        size_t before = local.free.count;
        size_t k = static_cast<size_t>(__builtin_popcountll(bits));

        local.free.dense[row] = 0;
        local.free.sparse = sparse & ~(1ULL << row);
        local.free.count = before - k;

        if (before == class_.count()) {
            SegmentHeader* hdr = slab_segment_header(*slabs, *idx);
            if (hdr) {
                uint32_t prev = hdr->live_slab_count.fetch_add(1, std::memory_order_acq_rel);
                if (prev == 0) {
                    hdr->free_since_ns.store(0, std::memory_order_release);
                }
            }
        }
        if (before - k == 0) {
            owned->sized[class_].pop(*slabs);
            detach(id, class_, *idx);
        }

        auto off = data->from_block(class_, *idx,
                                    Bit::from_loose(static_cast<uint16_t>(row * 64)));
        if (!off) return nullptr;
        c.bits = bits & (bits - 1);
        c.row_base = data->template offset_to_pointer<char>(*off);
        c.hdr = &local;
        c.idx = idx->get();
        c.stride = class_.size();
        c.slab_start = data->template offset_to_pointer<char>(
            *data->from_block(class_, *idx, Bit::from_loose(0)));
        c.slab_span = class_.count() * c.stride;
        cache_last = class_.index();
        cache_page_fill(reinterpret_cast<uintptr_t>(c.slab_start), &local, class_.index());
        unsigned first = static_cast<unsigned>(__builtin_ctzll(bits));
        return c.row_base + first * c.stride;
    }

    __attribute__((always_inline)) void* cache_malloc(ThreadId id, B class_) {
        Cache& c = cache[class_.index()];
        if (c.nfree) return c.freelist[--c.nfree];
        if (c.bits) {
            unsigned i = static_cast<unsigned>(__builtin_ctzll(c.bits));
            c.bits &= c.bits - 1;
            return c.row_base + i * c.stride;
        }
        return cache_refill(id, class_, c);
    }

    // Blocks of this thread's current slab: array push. Blocks of another
    // slab this thread owns: returned to that slab directly. Blocks of
    // another thread's slab in this process: kept in this thread's array
    // (the freeing thread reuses them), returned to the owner in batches.
    __attribute__((always_inline)) bool cache_free(ThreadId id, void* ptr, int pid) {
        Cache& last = cache[cache_last];
        uint64_t d = reinterpret_cast<uintptr_t>(ptr) - reinterpret_cast<uintptr_t>(last.slab_start);
        if (d < last.slab_span &&
            last.hdr->class_.load(std::memory_order_relaxed) == cache_last) {
            if (last.nfree == CACHE_CAP) cache_flush(id, last, pid);
            last.freelist[last.nfree++] = ptr;
            return true;
        }
        uint32_t block = 0, ci32 = 0;
        SlabLocal<B>* hdr = cache_locate(ptr, pid, &ci32, &block);
        if (!hdr) return false;
        uint8_t ci = static_cast<uint8_t>(ci32);
        Cache& c = cache[ci];
        if (c.hdr == hdr) {
            if (c.nfree == CACHE_CAP) cache_flush(id, c, pid);
            c.freelist[c.nfree++] = ptr;
            cache_last = ci;
            return true;
        }
        size_t count = hdr->free.count;
        if (hdr->owner.load(std::memory_order_relaxed) == id.internal()) {
            if (hdr->detached.load(std::memory_order_acquire) != 0) return false;
            if (count == 0 || count + 1 >= B::from_index(ci)->count()) return false;
            Bit bit = Bit::from_loose(static_cast<uint16_t>(block));
            hdr->free.dense[bit.row] |= 1ULL << bit.col;
            hdr->free.sparse |= 1ULL << bit.row;
            hdr->free.count = count + 1;
            return true;
        }
        if (c.nfree == CACHE_CAP) cache_flush(id, c, pid);
        c.freelist[c.nfree++] = ptr;
        return true;
    }

    void free_offset(ThreadId id, Offset<B> offset) {
        SlabIndex<B> idx = data->into_index(offset);

        int pid = slabs->find_process(idx.get());
        if (pid < 0) {
            LOG_WARN("free_offset: slab index " << idx.get()
                     << " out of range, skipping free");
            return;
        }
        size_t local_idx = idx.get() - slabs->cumulative[pid];
        auto [seg, seg_local_unused] = slabs->find_segment(pid, local_idx);
        (void)seg_local_unused;

        if (slabs->local_slice(pid, seg).base_ == nullptr) {
            auto check_fn = check_remote_fn().load(std::memory_order_acquire);
            if (check_fn) check_fn();
            if (slabs->local_slice(pid, seg).base_ == nullptr) {
                LOG_WARN("free_offset: slab segment not attached (pid=" << pid
                         << " seg=" << seg << "), skipping free");
                return;
            }
        }

        SlabLocal<B>& local = slabs->local(idx);

        if (local.owner.load(std::memory_order_acquire) == id.internal()) {
            free_local(id, idx, offset);
        } else {
            free_remote(id, idx);
        }

        if (reclaim_mode() == ReclaimMode::SYNC) {
            if constexpr (std::is_same_v<B, Small>) {
                auto fn = reclaim_fn_small().load(std::memory_order_acquire);
                if (fn) fn();
            } else if constexpr (std::is_same_v<B, Large>) {
                auto fn = reclaim_fn_large().load(std::memory_order_acquire);
                if (fn) fn();
            }
        }
    }

    void free_local(ThreadId id, SlabIndex<B> idx, Offset<B> offset) {
        B class_ = get_class(offset);
        Bit block = data->into_block(offset, class_);

        stat_recorder->record(id, stat::thread::EventType::Free, class_.size(), class_);

        // Track bytes freed from app
        if (uballoc::reclaim_stats_enabled().load(std::memory_order_relaxed)) {
            uballoc::add_app_bytes_freed(id.get(), class_.size());
        }

        SlabLocal<B>& local = slabs->local(idx);

#ifdef UBALLOC_RECOVER_CAS
        // disc 6 = ApplicationToSized
        // data = idx(32) | Bit::pack(block)(12)<<32
        store_state(owned->state, 0x16, idx.internal() |
            (Bit::pack(block) << 32));
#endif

        local.free.set(block);
        size_t count = local.free.len();

        if (count == 1) {
            attach(id, class_, idx);
        }

        if (count < class_.count()) return;

        owned->sized_to_unsized(id, *slabs, class_, idx);
        stat_recorder->record(id, stat::thread::EventType::SizedToUnsized, 0, class_);
        LOG_INFO("Transfer: " << idx.get() << " from sized (" << class_.size() << ") to unsized");

        SegmentHeader* hdr = slab_segment_header(*slabs, idx);
        if (hdr) {
            uint32_t prev = hdr->live_slab_count.fetch_sub(1, std::memory_order_acq_rel);
            if (prev == 1) {
                auto tp = std::chrono::steady_clock::now().time_since_epoch();
                uint64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(tp).count();
                hdr->free_since_ns.store(now_ns, std::memory_order_release);
                auto trigger = reclaim_trigger_fn().load(std::memory_order_acquire);
                if (trigger) trigger();
            }
        }

        unsized_to_global(id);
    }

    void free_remote(ThreadId id, SlabIndex<B> idx) {
        uint8_t class_raw = slabs->local(idx).class_.load(std::memory_order_relaxed);
        B class_ = B::from_index(class_raw).value_or(B());

        stat_recorder->record(id, stat::thread::EventType::Free, class_.size(), class_);

        // Track bytes freed from app (remote free path)
        if (class_.size() > 0 && uballoc::reclaim_stats_enabled().load(std::memory_order_relaxed)) {
            uballoc::add_app_bytes_freed(id.get(), class_.size());
        }

        auto& remote = slabs->remote(idx);

        // Bump version via help array so detect() can distinguish between
        // specific remote-free operations.
        Version ver = Version();
        if (help_) {
            Version current = help_->load(id, id);
            ver = current.next();
            help_->store(id, id, ver);
        }

#ifdef UBALLOC_RECOVER_CAS
        // disc 7 = Remote, data = idx(32) | ver(16)<<32 | last(1)<<48
        // last is initially 0, updated after CAS if this was the last free
        store_state(owned->state, 0x17,
            idx.internal() |
            (static_cast<uint64_t>(ver.value_) << 32));
#endif

        bool done = false;
        bool reclaimed = false;
        while (!done) {
            uint64_t remote_raw = remote.raw_.load(std::memory_order_acquire);
            auto meta = CasState<Remote>::unpack(remote_raw);

            // do_help: record observation for recovery
            if (help_ && meta.id) {
                help_->store(id, *meta.id, meta.version);
            }

            if (meta.inner.free > 0) {
                Remote new_meta{static_cast<uint16_t>(meta.inner.free - 1)};
                uint64_t new_raw = CasState<Remote>::pack(
                    CasState<Remote>{std::optional<ThreadId>(id), ver, new_meta});

                if (remote.raw_.compare_exchange_weak(remote_raw, new_raw,
                        std::memory_order_acq_rel, std::memory_order_relaxed)) {
                    flush(&remote.raw_, Invalidate::No);
                    fence();
                    done = true;
                    if (new_meta.free == 0) {
                        reclaimed = true;
#ifdef UBALLOC_RECOVER_CAS
                        // Update last flag in stored state
                        store_state(owned->state, 0x17,
                            idx.internal() |
                            (static_cast<uint64_t>(ver.value_) << 32) |
                            (1ULL << 48));
#endif
                    }
                }
            } else {
                done = true;
            }
        }

        if (reclaimed) {
            LOG_INFO("Reclaim: slab " << idx.get() << " fully freed remotely");
            slabs->local(idx).free.fill(class_.count());
            shared->push(id, *slabs, idx, idx, help_);

            SegmentHeader* hdr = slab_segment_header(*slabs, idx);
            if (hdr) {
                uint32_t prev = hdr->live_slab_count.fetch_sub(1, std::memory_order_acq_rel);
                if (prev == 1) {
                    auto tp = std::chrono::steady_clock::now().time_since_epoch();
                    uint64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(tp).count();
                    hdr->free_since_ns.store(now_ns, std::memory_order_release);
                    auto trigger = reclaim_trigger_fn().load(std::memory_order_acquire);
                    if (trigger) trigger();
                }
            }
        }
    }

    void claim(ThreadId id, B class_, SlabIndex<B> idx) {
        stat_recorder->record(id, stat::thread::EventType::Claim, 0, class_);

        slabs->local(idx).steal(id);
        owned->unsized.push(*slabs, idx);

        unsized_to_global(id);
    }

    void unsized_to_global(ThreadId id) {
        size_t count = owned->unsized.len();
        if (count <= count_cache_slab().load(std::memory_order_relaxed)) return;

        stat_recorder->record(id, stat::thread::EventType::UnsizedToGlobal);

        size_t batch = batch_global_push().load(std::memory_order_relaxed);
        auto trace_vec = owned->unsized.trace(*slabs);

        if (trace_vec.empty()) return;

        size_t take = std::min(batch, trace_vec.size());
        SlabIndex<B> head = trace_vec[0];
        SlabIndex<B> tail = trace_vec[take - 1];

        LOG_INFO("Transfer: " << head.get() << "..=" << tail.get() << " from unsized to global");

#ifdef UBALLOC_RECOVER_CAS
        // disc 3 = UnsizedToGlobalSave — store head index (matches
        // what unsized.peek() returns, so recovery handler can compare)
        store_state(owned->state, 0x13, head.internal());
#endif

        uint32_t next = slabs->local(tail).next.load(std::memory_order_relaxed);
        owned->unsized.set((next > 0) ? std::optional<SlabIndex<B>>(SlabIndex<B>::unpack(next)) : std::nullopt,
                          count - batch);

#ifdef UBALLOC_RECOVER_CAS
        // disc 4 = UnsizedToGlobal — store head index + version.
        // Must store the NEXT version (V+1), matching the version
        // SlabStackGlobal::push will CAS with. push calls
        // help->load(id,id).next() internally, so we do the same here.
        {
            Version ver = Version();
            if (help_) {
                Version current = help_->load(id, id);
                ver = current.next();
            }
            store_state(owned->state, 0x14,
                head.internal() |
                (static_cast<uint64_t>(ver.value_) << 32));
        }
#endif

        shared->push(id, *slabs, head, tail, help_);

#ifdef UBALLOC_RECOVER_CAS
        owned->state.clear();
#endif
    }

    std::vector<stat::Report> report(ThreadId id) {
        return stat_recorder->report(id);
    }
};

}
