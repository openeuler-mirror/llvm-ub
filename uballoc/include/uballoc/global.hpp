// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <mutex>
#include <atomic>
#include <cstring>
#include <cstdlib>
#include <cerrno>
#include <array>
#include <type_traits>
#include <unistd.h>

#include "allocator.hpp"
#include "allocator_types.hpp"
#include "thread.hpp"
#include "heap.hpp"
#include "huge.hpp"
#include "shared_layout.hpp"
#include "distributed_backend.hpp"
#include "published.hpp"
#include "interleave.hpp"
#include "fault_handler.hpp"
#include "uffd_handler.hpp"
#include "reclaim_mode.hpp"
#include "reclaim_thread.hpp"
#include "heartbeat_thread.hpp"

namespace uballoc {

// Defrag hint — a live allocation in a low-occupancy memory region.
struct DefragHint {
    void* ptr;
    size_t size;
    double occupancy;
};

template<typename BackendT = DistributedShmBackend<>>
class GlobalAllocator {
private:
    static GlobalAllocator<BackendT>* instance_;

    BackendT backend_;

    std::array<typename BackendT::AllocatorShared*, MAX_PROCESSES> distributed_shared_ptrs_;
    std::array<HeapShared<Small>*, MAX_PROCESSES> small_shared_ptrs_;
    std::array<HeapShared<Large>*, MAX_PROCESSES> large_shared_ptrs_;
    std::array<HugeShared*, MAX_PROCESSES> huge_shared_ptrs_;
    std::array<ThreadArray<AllocatorOwned>*, MAX_PROCESSES> distributed_owned_arrays_;

    std::array<HelpArray*, MAX_PROCESSES> help_array_ptrs_;
    std::array<std::atomic<uint16_t>*, MAX_PROCESSES> help_data_ptrs_;

    HeapOwned<Small> small_owned_[COUNT_THREAD];
    HeapOwned<Large> large_owned_[COUNT_THREAD];

    std::mutex init_mutex_;
    bool initialized_;
    pid_t init_pid_ = 0;  // PID at init() time; fork-child detection

    Slab<Small> small_slab_;
    Data<Small> small_data_;
    Slab<Large> large_slab_;
    Data<Large> large_data_;
    Data<HugeSize> huge_data_;

    std::array<size_t, MAX_PROCESSES + 1> cumulative_small_;
    std::array<size_t, MAX_PROCESSES + 1> cumulative_large_;
    int total_processes_;
    int rank_;
    size_t num_cores_;

    char* data_huge_base_;
    std::array<char*, MAX_PROCESSES> data_huge_base_ptrs_;

    // Million-type-id published registry (million_type_id_registry.md).
    // Single shared direct-indexed array, split into at most
    // REGISTRY_MAX_CHUNKS shims of one chip block each, mapped
    // contiguously in the reserved registry VA.
    struct RegistryChunk {
        void* mapping = nullptr;
        size_t bytes = 0;  // mapped (rounded) size
        typename BackendT::ShmHandle handle = BackendT::INVALID_HANDLE;
    };
    PublishedEntryV2* registry_entries_ = nullptr;
    uint64_t registry_max_type_id_ = 0;
    uint32_t registry_chunk_count_ = 0;
    RegistryChunk registry_chunks_[REGISTRY_MAX_CHUNKS];

    // Interleaved allocations (interleave.hpp): the table of allocations
    // and, per allocation, whether this process has mapped its pieces.
    std::mutex iv_mutex_;
    InterleaveTable* iv_table_ = nullptr;
    size_t iv_table_bytes_ = 0;
    typename BackendT::ShmHandle iv_table_handle_ = BackendT::INVALID_HANDLE;
    std::array<std::atomic<bool>, INTERLEAVE_MAX_ALLOCS> iv_mapped_{};

    std::unique_ptr<ReclaimThread> reclaim_thread_;
    pid_t reclaim_creator_pid_ = 0;

    std::unique_ptr<HeartbeatThread> heartbeat_thread_;
    pid_t heartbeat_creator_pid_ = 0;

    static std::atomic<uint16_t> g_next_thread_id_;

    static thread_local uint16_t tl_thread_id_;
    static thread_local Allocator<void, void>* tl_allocator_ptr_;
    static thread_local bool tl_thread_initialized_;

public:
    GlobalAllocator() : initialized_(false),
                        total_processes_(1), rank_(0),
                        num_cores_(MAX_NUM_CORES),
                        data_huge_base_(nullptr),
                        registry_entries_(nullptr),
                        registry_max_type_id_(0) {
        instance_ = this;
        for (size_t i = 0; i < MAX_PROCESSES; ++i) {
            distributed_shared_ptrs_[i] = nullptr;
            small_shared_ptrs_[i] = nullptr;
            large_shared_ptrs_[i] = nullptr;
            huge_shared_ptrs_[i] = nullptr;
            distributed_owned_arrays_[i] = nullptr;
            help_array_ptrs_[i] = nullptr;
            help_data_ptrs_[i] = nullptr;
            // (registry_ptrs_ no longer needed — single shared registry)
            data_huge_base_ptrs_[i] = nullptr;
        }
        cumulative_small_[0] = 0;
        cumulative_small_[1] = 0;
        cumulative_large_[0] = 0;
        cumulative_large_[1] = 0;
    }

    static GlobalAllocator<BackendT>& get() {
        if (!instance_) {
            static GlobalAllocator<BackendT> inst;
            instance_ = &inst;
        }
        return *instance_;
    }

    // -----------------------------------------------------------------------
    // init() is the primary entry point. Parameter-free: reads UBALLOC_HEAP_ID
    // from the environment, discovers rank and membership at runtime via the
    // bootstrap PID table. Idempotent — calling it again after initialization
    // is a no-op (just ensures thread init).
    //
    // Contract: applications MUST call uballoc::init() before any direct
    // access to remote shared memory. malloc/free/lookup_by_type auto-call
    // init() on first use as a safety net, but explicit init() is the
    // recommended pattern for code that touches remote shms before any
    // allocator call.
    // -----------------------------------------------------------------------
    void init() {
        // Fork-child detection: if forked after init, clear inherited
        // state so init() re-runs (claim_rank gives child its own rank).
        // Placed in init() (not just current_allocator()) so that
        // publish/lookup/init_thread etc. also benefit.
        // Gated by tl_allocator_ptr_ (non-null = inherited from parent)
        // so first-time init never calls getpid(). (PR #25 P2-2)
        if (initialized_ && tl_allocator_ptr_ && init_pid_ != 0 && ::getpid() != init_pid_) {
            soft_reset();
        }
        if (initialized_) {
            ensure_thread_init();
            return;
        }
        std::lock_guard<std::mutex> lock(init_mutex_);
        if (initialized_) {
            ensure_thread_init();
            return;
        }

        const char* heap_id_env = std::getenv("UBALLOC_HEAP_ID");
        if (!heap_id_env || !*heap_id_env) {
            LOG_WARN("init: UBALLOC_HEAP_ID env var not set");
            return;
        }
        do_lazy_init(std::string(heap_id_env));
    }

    void do_lazy_init(const std::string& heap_id) {
        BackendT::ShmProvider::provider_init();

        auto join_res = backend_.bootstrap_join(heap_id);
        if (is_err(join_res)) {
            return;
        }
        auto [va_base, reserved, is_p0] = unwrap(join_res);

        // R7: Cache local node slot_id AFTER bootstrap_join (which
        // initializes the UBSE runtime via shm_create). claim_rank uses
        // this for same-node vs cross-node dead-slot detection.
        // For POSIX (is_single_node), local_node_slot_id_ stays at 0.
        if constexpr (!BackendT::ShmProvider::is_single_node) {
            BackendT::ShmProvider::cache_local_node_slot_id();
            backend_.local_node_slot_id_ = BackendT::ShmProvider::get_local_node_slot_id();
        }

        if (!is_p0) {
            if (g_early_va.reserved && g_early_va.base != va_base) {
                release_va_reservation(g_early_va.base);
            }
            if (reserved && !try_reserve_va(va_base)) {
                LOG_INFO("init: VA at 0x" << std::hex << va_base
                         << " already mapped (inherited), adopting" << std::dec);
                reserved = (g_va_reservation_active && g_va_reservation_base == va_base);
            }
        }

        backend_.va_base_ = va_base;
        backend_.va_reserved_ = reserved;
        backend_.heap_id_ = heap_id;

        // CC: resolve cc_default_ and set cc_mode_enabled() BEFORE
        // claim_rank/bootstrap_join — both paths have CC cache maintenance
        // (dc cvac/dc civac) gated by cc_mode_enabled(). If the flag is set
        // only after claim_rank (as it was before this fix), those maintenance
        // ops are skipped, defeating the purpose of CC mode during bootstrap.
        {
            typename BackendT::Config early_config;
            const char* coh_env = std::getenv("UBALLOC_COHERENCE");
            if (coh_env && *coh_env) {
                std::string coh(coh_env);
                if (coh == "cc") {
                    early_config.cc_default_ = true;
                } else if (coh == "nc" || coh == "NC") {
                    early_config.cc_default_ = false;
                } else {
                    early_config.cc_default_ = BackendT::ShmProvider::share_cacheable_supported();
                }
            } else {
                early_config.cc_default_ = BackendT::ShmProvider::share_cacheable_supported();
            }
            cc_mode_enabled().store(early_config.cc_default_, std::memory_order_release);
            g_uffd_cc_mode.store(early_config.cc_default_, std::memory_order_release);
        }

        int rank = backend_.claim_rank();
        if (rank < 0) {
            LOG_WARN("init: all " << MAX_PROCESSES << " slots in use");
            return;
        }

        rank_ = rank;
        backend_.rank_ = rank;
        total_processes_ = static_cast<int>(MAX_PROCESSES);

        // §1 (steps 7-8): Assign node_index via CAS. For POSIX, this is
        // a no-op (my_node_index_ stays at 0). For UBSE, determines which
        // node this process is on by scanning bootstrap slots. Must run
        // AFTER claim_rank (needs rank) and BEFORE incrementing
        // node_proc_count / bootstrap_refcount (needs my_node_index_).
        backend_.assign_node_index();

        // §5b: Increment node_proc_count and bootstrap_refcount for this
        // process's node. Indexed by my_node_index_ (set above).
        // node_proc_count: decremented in destructor; reaches 0 → last
        // process on node → triggers unlink_node_shms + wait_for_unreferenced.
        // bootstrap_refcount: decremented in cleanup_bootstrap_mapping;
        // reaches 0 → last process calls shm_detach_by_name(bootstrap).
        if (backend_.bootstrap_block_ && backend_.my_node_index_ < MAX_PROCESSES) {
            backend_.bootstrap_block_->node_proc_count[backend_.my_node_index_]
                .fetch_add(1, std::memory_order_acq_rel);
            backend_.bootstrap_block_->bootstrap_refcount[backend_.my_node_index_]
                .fetch_add(1, std::memory_order_acq_rel);
        }

        long hw_cores = sysconf(_SC_NPROCESSORS_ONLN);
        num_cores_ = (hw_cores > 0) ? static_cast<size_t>(hw_cores) : MAX_NUM_CORES;
        if (num_cores_ > MAX_NUM_CORES) num_cores_ = MAX_NUM_CORES;
        g_next_thread_id_.store(static_cast<uint16_t>(rank * num_cores_),
                                std::memory_order_relaxed);

        LOG_INFO("init: rank=" << rank << " is_p0=" << is_p0
                 << " num_cores=" << num_cores_ << " total=" << total_processes_);

        typename BackendT::Config config;
        config.rank = rank;
        config.total_processes = static_cast<int>(MAX_PROCESSES);
        for (size_t k = 0; k < MAX_PROCESSES; ++k) {
            config.slab_count_small[k] = 0;
            config.slab_count_large[k] = 0;
            config.huge_slots[k] = 0;
        }
        // CC: heap-level coherence switch. The default is determined
        // by feature-bit probing: on Sharing(CC)+ fabrics (ub_feature bit 3 set,
        // see ShmProvider::share_cacheable_supported), CC is the correct default
        // — NC (O_SYNC) opens are rejected by the device driver on Sharing(CC)+
        // fabrics, so the application has no choice but CC. On Sharing(CC)−
        // fabrics, NC is the default (only NC is usable; CC degrades to NC).
        //
        // UBALLOC_COHERENCE env is a MANDATORY OVERRIDE on top of the probed
        // default:
        //   UBALLOC_COHERENCE=cc  → force CC (skip probe; useful for testing)
        //   UBALLOC_COHERENCE=nc  → force NC (override a Sharing(CC)+ probe)
        //   unset                 → use the probed default
        //
        // Each rank resolves cc_default_ independently (env + ub_feature probe).
        // There is no shared-memory broadcast — config is a per-rank local struct.
        // Consistency across ranks relies on: (1) all nodes in a cluster have the
        // same ub_feature (same fabric model), and (2) UBALLOC_COHERENCE env is
        // set uniformly by the deployment (or unset everywhere, relying on the
        // probe). Mismatched settings across ranks produce mixed CC/NC segments,
        // which the device-driver open() layer rejects (EPERM/EINVAL on NC open
        // of a CC segment, or vice versa) — a fail-loud guard rather than silent
        // corruption. Metadata segments follow cc_default_ (see create_own_regions);
        // on Sharing(CC)+ fabrics a NC (O_SYNC) open is rejected by the device
        // driver, so metadata must be CC to allow cross-node attach.
        {
            const char* coh_env = std::getenv("UBALLOC_COHERENCE");
            if (coh_env && *coh_env) {
                std::string coh(coh_env);
                if (coh == "cc") {
                    // Force CC, but if the fabric doesn't support Share(CC)+,
                    // the daemon will reject every CC create and degrade to NC.
                    // Probe ub_feature upfront: if unsupported, skip the
                    // per-segment create+degrade overhead by setting NC now.
                    bool supported = BackendT::ShmProvider::share_cacheable_supported();
                    if (!supported) {
                        config.cc_default_ = false;
                        LOG_WARN("UBALLOC_COHERENCE=cc (override) but ub_feature "
                                 "shows Share(CC)- — overriding to NC. CC segments "
                                 "cannot be created on this fabric; setting NC "
                                 "avoids per-segment create+degrade overhead.");
                    } else {
                        config.cc_default_ = true;
                        LOG_INFO("UBALLOC_COHERENCE=cc (override) — new segments "
                                 "(metadata + data + registry) will be created cacheable (CC). "
                                 "Read-mostly contract applies..");
                    }
                } else if (coh == "nc" || coh == "NC") {
                    config.cc_default_ = false;
                    LOG_INFO("UBALLOC_COHERENCE=nc (override) — new segments "
                             "will be created NC. Note: on Sharing(CC)+ fabrics the NC "
                             "(O_SYNC) open may be rejected by the device driver.");
                } else {
                    LOG_WARN("UBALLOC_COHERENCE='" << coh
                             << "' unrecognized (expected 'cc' or 'nc'), "
                             << "falling back to probed default");
                    config.cc_default_ = BackendT::ShmProvider::share_cacheable_supported();
                }
            } else {
                // No env override: probe ub_feature for the default.
                bool probed = BackendT::ShmProvider::share_cacheable_supported();
                config.cc_default_ = probed;
                if (probed) {
                    LOG_INFO("ub_feature Share(CC)+ detected — new segments "
                             "(metadata + data + registry) will be created cacheable (CC). "
                             "Read-mostly contract applies.. "
                             "(Set UBALLOC_COHERENCE=nc to override.)");
                } else {
                    LOG_INFO("ub_feature Share(CC)- detected — new segments "
                             "will be created NC (strongly consistent). "
                             "(Set UBALLOC_COHERENCE=cc to override.)");
                }
            }
        }

        typename BackendT::VALayout va_layout = BackendT::VALayout::compute(
            config, BackendT::ShmProvider::min_shm_size, va_base);

        LOG_INFO("init: VA layout computed, base=0x" << std::hex << va_base
                 << " metadata_va[rank]=0x" << va_layout.metadata_va[rank] << std::dec);

        cumulative_small_[0] = 0;
        cumulative_large_[0] = 0;
        for (size_t k = 0; k < MAX_PROCESSES; ++k) {
            cumulative_small_[k + 1] = (k + 1) * va_layout.slabs_per_process_small;
            cumulative_large_[k + 1] = (k + 1) * va_layout.slabs_per_process_large;
        }

        typename BackendT::SharedRegionLayout own_sl =
            compute_distributed_shared_region_layout<typename BackendT::AllocatorShared>(
                rank, static_cast<int>(MAX_PROCESSES), 0, 0, 0);

        backend_.rank_ = rank;
        backend_.total_processes_ = static_cast<int>(MAX_PROCESSES);
        backend_.config_ = config;
        // cc_mode_enabled() was already set before claim_rank — re-affirm in
        // case config resolved a different value (e.g. env override changed).
        cc_mode_enabled().store(config.cc_default_, std::memory_order_release);
        g_uffd_cc_mode.store(config.cc_default_, std::memory_order_release);
        backend_.va_layout_ = va_layout;

        // Enable uffd BEFORE creating any device-backed mappings in the VA
        // reservation. On UBSE, mprotect(PROT_READ|PROT_WRITE) on the ~28TB
        // PROT_NONE range fails with EOPNOTSUPP if device-backed mappings
        // (from create_own_regions, attach_and_map_remote_region, etc.) are
        // already present. When the constructor(102) finds an existing
        // bootstrap (reused HEAP_ID), it runs mprotect early and succeeds.
        // When the bootstrap doesn't exist yet (fresh HEAP_ID), the
        // constructor defers and try_enable_uffd_locked() must run here,
        // before any segments are created.
        // CC: set CC mode for uffd handler (metadata attaches use CC
        // when cc_default_ is true — Sharing(CC)+ requires CC for all
        // shm including metadata, or cross-node reads get stale data).
        extern std::atomic<bool> g_uffd_cc_mode;
        g_uffd_cc_mode.store(config.cc_default_, std::memory_order_release);
        try_enable_uffd_locked();

        auto create_res = backend_.create_own_regions(
            own_sl.total_size, 0, 0, 0);
        if (is_err(create_res)) return;
        LOG_INFO("init: own regions created");

        {
            char* base = static_cast<char*>(backend_.metadata_address(rank));
            auto* layout = reinterpret_cast<SharedLayout*>(base);
            layout->magic = SharedLayout::MAGIC;
            layout->layout_version = SharedLayout::LAYOUT_VERSION;
            layout->_padding0 = 0;
            layout->slab_count_small = 0;
            layout->slab_count_large = 0;
            layout->slab_capacity_small = 0;
            layout->slab_capacity_large = 0;

            typename BackendT::SharedRegionLayout own_offsets =
                compute_distributed_shared_region_layout<typename BackendT::AllocatorShared>(
                    rank, static_cast<int>(MAX_PROCESSES), 0, 0, 0);
            layout->help_array_offset = own_offsets.help_array_offset;
            layout->allocator_shared_offset = own_offsets.allocator_shared_offset;
            layout->small_shared_offset = own_offsets.small_shared_offset;
            layout->large_shared_offset = own_offsets.large_shared_offset;
            layout->huge_shared_offset = own_offsets.huge_shared_offset;
            layout->owned_array_offset = own_offsets.owned_array_offset;
            layout->total_shared_size = own_offsets.total_size;
            layout->seg_dir_small_offset = own_offsets.seg_dir_small_offset;
            layout->seg_dir_large_offset = own_offsets.seg_dir_large_offset;
            layout->seg_dir_huge_offset = own_offsets.seg_dir_huge_offset;

            // Published registry is in a dedicated shm, not in per-process
            // metadata — initialized in init_published_registry().

            for (int b = 0; b < 3; ++b) {
                SegmentDirectory* dir = backend_.segment_directory(rank, b);
                if (dir) dir->init();
            }

            // Compute and store CRC over all immutable
            // fields (magic..seg_dir_huge_offset) BEFORE the ready_flag
            // publish store. Readers acquire on ready_flag and then
            // recompute the CRC to verify no torn write occurred.
            layout->crc32 = layout->compute_checksum();

            layout->ready_flag.store(1, std::memory_order_release);
            flush(layout, Invalidate::No);
            fence();
#ifdef __aarch64__
            // CC mode: do explicit dc cvac + dsb sy on SharedLayout
            // gated by cc_mode_enabled(). Without this, cross-node
            // readers (uffd handler, wire_up_process) read stale SharedLayout
            // fields (seg_dir offsets = 0 → seg_dir_offset_zero crash).
            if (cc_mode_enabled().load(std::memory_order_relaxed)) {
                size_t layout_size = offsetof(SharedLayout, crc32) + sizeof(uint32_t);
                char* p = reinterpret_cast<char*>(layout);
                for (size_t off = 0; off < layout_size; off += 64) {
                    asm volatile("dc cvac, %0" : : "r"(p + off) : "memory");
                }
                asm volatile("dsb sy" ::: "memory");
            }
#endif
        }

        backend_.set_slot_ready(rank, own_sl.total_size);

        if (rank != 0) {
            if (!backend_.wait_for_slot_ready(0, 30000)) {
                LOG_WARN("init: timeout waiting for P0 slot ready");
                return;
            }
            typename BackendT::SharedRegionLayout p0_sl =
                compute_distributed_shared_region_layout<typename BackendT::AllocatorShared>(
                    0, static_cast<int>(MAX_PROCESSES), 0, 0, 0);
            auto res = backend_.attach_and_map_remote_region(
                0, BackendT::METADATA, p0_sl.total_size,
                reinterpret_cast<void*>(va_layout.metadata_va[0]), 0,
                &backend_.metadata_handles_[0],
                backend_.config_.cc_default_);
            if (is_err(res)) {
                LOG_WARN("init: failed to attach P0 metadata");
                return;
            }
            backend_.metadata_regions_[0] = unwrap(res);
        }

        wire_up_process(rank);
        // If wire_up_process(rank) failed (CRC mismatch on self metadata),
        // it returns without setting up pointers. Abort init cleanly.
        if (small_shared_ptrs_[rank] == nullptr) {
            LOG_WARN("init: wire_up_process(rank) failed — aborting init");
            return;
        }
        if (rank != 0) {
            wire_up_process(0);
            // If wire_up_process(0) failed (CRC mismatch / ready_flag
            // timeout), it returns without setting up P0's pointers.
            // Abort init cleanly — caller checks is_initialized().
            if (small_shared_ptrs_[0] == nullptr) {
                LOG_WARN("init: wire_up_process(0) failed — aborting init");
                return;
            }
        }

        distributed_shared_ptrs_[rank]->init_help(
            rank, static_cast<int>(MAX_PROCESSES), num_cores_);
        for (size_t k = 0; k < MAX_PROCESSES; ++k) {
            if (help_array_ptrs_[k] && help_data_ptrs_[k]) {
                distributed_shared_ptrs_[rank]->set_slice(
                    static_cast<int>(k), help_array_ptrs_[k], help_data_ptrs_[k]);
            }
        }

        small_shared_ptrs_[rank]->init_bump();
        large_shared_ptrs_[rank]->init_bump();
        small_shared_ptrs_[rank]->init_growth(0);
        large_shared_ptrs_[rank]->init_growth(0);
        huge_shared_ptrs_[rank]->init_growth(0);

        grow_fn_small().store(&GlobalAllocator<BackendT>::grow_small_static,
                              std::memory_order_release);
        grow_fn_large().store(&GlobalAllocator<BackendT>::grow_large_static,
                              std::memory_order_release);
        grow_fn_small_on().store(&GlobalAllocator<BackendT>::grow_small_on_static,
                                 std::memory_order_release);
        grow_fn_large_on().store(&GlobalAllocator<BackendT>::grow_large_on_static,
                                 std::memory_order_release);
        slab_backing_node_fn<Small>().store(
            &GlobalAllocator<BackendT>::slab_backing_small_static,
            std::memory_order_release);
        slab_backing_node_fn<Large>().store(
            &GlobalAllocator<BackendT>::slab_backing_large_static,
            std::memory_order_release);
        grow_fn_huge_on().store(&GlobalAllocator<BackendT>::grow_huge_on_static,
                                std::memory_order_release);
        huge_slot_backing_node_fn().store(
            &GlobalAllocator<BackendT>::huge_slot_backing_static,
            std::memory_order_release);
        grow_fn_huge().store(&GlobalAllocator<BackendT>::grow_huge_static,
                              std::memory_order_release);
        check_remote_fn().store(&GlobalAllocator<BackendT>::check_remote_segments_static,
                                std::memory_order_release);
        reclaim_fn_small().store(&GlobalAllocator<BackendT>::reclaim_small_static,
                                 std::memory_order_release);
        reclaim_fn_large().store(&GlobalAllocator<BackendT>::reclaim_large_static,
                                 std::memory_order_release);
        reclaim_trigger_fn().store(&GlobalAllocator<BackendT>::reclaim_trigger_static,
                                   std::memory_order_release);
        unlink_process_fn().store(&GlobalAllocator<BackendT>::unlink_process_static,
                                  std::memory_order_release);
        backend_.init_reclaim_params();

        // Publish an initial heartbeat immediately after init_reclaim_params
		// (which configures the interval). This makes us visible to peers
		// without waiting for the first scan cycle, and ensures tests with
		// short timeouts can detect a live process on the first poll.
		// Subsequent writes are rate-limited by heartbeat_interval_ns_ in
		//  write_heartbeat().
        backend_.write_heartbeat();

        // Published registry: create (P0) or attach (non-P0) the dedicated
        // registry shm. Must run AFTER wire_up_process (needs bootstrap)
        // and AFTER init_reclaim_params (P0's capacity is published to the
        // bootstrap block for late joiners).
        init_published_registry();

        small_slab_ = Slab<Small>();
        large_slab_ = Slab<Large>();
        small_slab_.set_segment_params(va_layout.slabs_per_process_small,
                                       va_layout.slabs_per_segment_small);
        large_slab_.set_segment_params(va_layout.slabs_per_process_large,
                                       va_layout.slabs_per_segment_large);
        small_slab_.set_cumulative(cumulative_small_.data(),
                                   static_cast<int>(MAX_PROCESSES));
        large_slab_.set_cumulative(cumulative_large_.data(),
                                   static_cast<int>(MAX_PROCESSES));

        char* global_data_small_start = reinterpret_cast<char*>(
            backend_.segment_va(0, 0, 0));
        auto small_seg_layout = SegmentLayout<Small>::compute(
            SegmentLayout<Small>::virtual_slabs_per_segment());
        size_t total_slab_count_small = cumulative_small_[MAX_PROCESSES];
        small_data_.init_segmented(
            reinterpret_cast<Page*>(global_data_small_start),
            total_slab_count_small, total_slab_count_small,
            SEGMENT_VA_SIZE, SegmentLayout<Small>::virtual_slabs_per_segment(),
            small_seg_layout.data_offset);
        small_data_.set_slabs(&small_slab_);

        char* global_data_large_start = reinterpret_cast<char*>(
            backend_.segment_va(0, 1, 0));
        auto large_seg_layout = SegmentLayout<Large>::compute(
            SegmentLayout<Large>::virtual_slabs_per_segment());
        size_t total_slab_count_large = cumulative_large_[MAX_PROCESSES];
        large_data_.init_segmented(
            reinterpret_cast<Page*>(global_data_large_start),
            total_slab_count_large, total_slab_count_large,
            SEGMENT_VA_SIZE, SegmentLayout<Large>::virtual_slabs_per_segment(),
            large_seg_layout.data_offset);
        large_data_.set_slabs(&large_slab_);

        char* global_data_huge_start = reinterpret_cast<char*>(
            backend_.segment_va(rank, 2, 0));
        huge_data_ = Data<HugeSize>(
            reinterpret_cast<Page*>(global_data_huge_start));
        data_huge_base_ = global_data_huge_start;

        for (int k = 0; k < static_cast<int>(MAX_PROCESSES); ++k) {
            data_huge_base_ptrs_[k] = reinterpret_cast<char*>(
                backend_.va_layout_.data_huge_va[k]);
        }

        check_remote_segments();
        LOG_INFO("init complete: rank=" << rank_);

        {
            const char* aff_env = std::getenv("UBALLOC_AFFINITY_MODE");
            if (aff_env) {
                std::string s(aff_env);
                if (s == "reuse-first" || s == "reuse_first") {
                    affinity_mode().store(
                        static_cast<size_t>(AffinityMode::ReuseFirst),
                        std::memory_order_release);
                    LOG_INFO("init: affinity_mode=ReuseFirst (borrow early)");
                } else {
                    affinity_mode().store(
                        static_cast<size_t>(AffinityMode::Strict),
                        std::memory_order_release);
                    LOG_INFO("init: affinity_mode=Strict (borrow after growth)");
                }
            } else {
                LOG_INFO("init: affinity_mode=Strict (default, borrow after growth)");
            }
        }

        initialized_ = true;
        init_pid_ = ::getpid();
        ensure_thread_init();

        ReclaimMode mode = parse_reclaim_mode_from_env();
        set_reclaim_mode(mode);
        bool is_fork_child = (reclaim_creator_pid_ != 0 &&
                              ::getpid() != reclaim_creator_pid_);
        reclaim_creator_pid_ = ::getpid();
        // Start ReclaimThread only if: ASYNC mode, reclaim enabled,
        // and not a fork child (short-lived, doesn't need background reclaim).
        if (mode == ReclaimMode::ASYNC && backend_.return_enabled() && !is_fork_child) {
            reclaim_thread_ = std::make_unique<ReclaimThread>();
            reclaim_thread_->set_scan_fn(&GlobalAllocator<BackendT>::scan_all_segments_static);
            reclaim_thread_->set_deadline_fn(&GlobalAllocator<BackendT>::compute_reclaim_deadline_static);
            // Read scan interval from env (default 5s)
            uint64_t scan_ms = 5000;
            const char* si = std::getenv("UBALLOC_RECLAIM_SCAN_INTERVAL_MS");
            if (si) {
                int ms = std::atoi(si);
                if (ms > 0) scan_ms = static_cast<uint64_t>(ms);
            }
            reclaim_thread_->start(scan_ms);
        }

        // Start independent HeartbeatThread.
        {
            bool hb_fork_child = (heartbeat_creator_pid_ != 0 &&
                                  ::getpid() != heartbeat_creator_pid_);
            heartbeat_creator_pid_ = ::getpid();
            if (backend_.heartbeat_enabled_ && !hb_fork_child) {
                heartbeat_thread_ = std::make_unique<HeartbeatThread>();
                heartbeat_thread_->set_write_fn(
                    &GlobalAllocator<BackendT>::write_heartbeat_static);
                heartbeat_thread_->start(
                    backend_.heartbeat_interval_ns_ / 1'000'000ULL);
            }
        }
    }

    void wire_up_process(int k) {
        char* metadata_base = static_cast<char*>(backend_.metadata_address(k));
        if (!metadata_base) return;

        if (k == 0 && rank_ != 0) {
            auto* p0_layout = reinterpret_cast<SharedLayout*>(metadata_base);
            // Poll ready_flag, then verify CRC. If the CRC fails (torn
            // write / post-publish corruption / version mismatch), retry
            // with a bounded limit of 30s (30000 × 1ms). After max
            // retries, abort init() — the original behavior was to wait
            // forever; this bounded abort means P0 startup must complete
            // within 30s or P1 will give up (caller checks is_initialized()).
            constexpr int CRC_MAX_RETRIES = 30000;  // 30s at 1ms/poll
            constexpr int CRC_LOG_INTERVAL = 1000;   // log every ~1s
            int crc_retries = 0;
            while (true) {
                if (p0_layout->ready_flag.load(std::memory_order_acquire) == 1) {
                    uint32_t stored = p0_layout->crc32;
                    uint32_t actual = p0_layout->compute_checksum();
                    if (stored == actual) break;
                    // CRC mismatch — treat as not-ready, retry
                    if ((crc_retries % CRC_LOG_INTERVAL) == 0) {
                        LOG_WARN("wire_up_process: P0 metadata CRC mismatch"
                                  << " (stored=0x" << std::hex << stored
                                  << " actual=0x" << actual << std::dec
                                  << ") retry " << crc_retries
                                  << "/" << CRC_MAX_RETRIES);
                    }
                    if (++crc_retries >= CRC_MAX_RETRIES) {
                        LOG_WARN("wire_up_process: P0 metadata CRC mismatch"
                                  << " — giving up after " << CRC_MAX_RETRIES
                                  << " retries, aborting init"
                                  << " (P0 layout_version=" << p0_layout->layout_version
                                  << ", expected=" << SharedLayout::LAYOUT_VERSION
                                  << "; possible version mismatch or corruption)");
                        return;  // abort init; caller checks is_initialized()
                    }
                    ::usleep(1000);
                } else {
                    ::usleep(1000);
                    // ready_flag not set yet — count toward retry budget
                    // to avoid waiting forever if P0 crashed mid-init
                    if (++crc_retries >= CRC_MAX_RETRIES) {
                        LOG_WARN("wire_up_process: P0 ready_flag timeout"
                                  << " (" << CRC_MAX_RETRIES << "ms) — aborting");
                        return;
                    }
                }
            }

            // Explicit layout_version check (CRC alone detects torn writes
            // but not mixed-version processes: if both sides keep the same
            // LAYOUT_VERSION, the CRC matches while the on-wire encoding of
            // slot values / slot array selection differs, silently corrupting
            // shared state). Reject before reading any shared fields.
            if (p0_layout->layout_version != SharedLayout::LAYOUT_VERSION) {
                LOG_WARN("wire_up_process: P0 layout_version="
                         << p0_layout->layout_version
                         << " does not match expected=" << SharedLayout::LAYOUT_VERSION
                         << " — mixed-version processes on the same heap are not"
                         << " supported (slot-value encoding / slots array changed"
                         << " in this version). Aborting init.");
                return;  // abort init; caller checks is_initialized()
            }
        }

        typename BackendT::SharedRegionLayout ksl;
        if (k == 0) {
            auto* layout = reinterpret_cast<SharedLayout*>(metadata_base);
            // For self (rank_==0), verify own CRC as a post-write self-check
            // (catches bit-rot / write errors). If mismatch, return early —
            // reading the corrupted offset fields would crash.
            if (rank_ == 0) {
                uint32_t stored = layout->crc32;
                uint32_t actual = layout->compute_checksum();
                if (stored != actual) {
                    LOG_WARN("wire_up_process: self metadata CRC mismatch"
                              << " (stored=0x" << std::hex << stored
                              << " actual=0x" << actual << std::dec
                              << ") — aborting wire_up_process");
                    return;
                }
            }
            ksl = compute_distributed_shared_region_layout<typename BackendT::AllocatorShared>(
                0, static_cast<int>(MAX_PROCESSES), 0, 0, 0);
            ksl.help_array_offset = layout->help_array_offset;
            ksl.allocator_shared_offset = layout->allocator_shared_offset;
            ksl.small_shared_offset = layout->small_shared_offset;
            ksl.large_shared_offset = layout->large_shared_offset;
            ksl.huge_shared_offset = layout->huge_shared_offset;
            ksl.owned_array_offset = layout->owned_array_offset;
            ksl.seg_dir_small_offset = layout->seg_dir_small_offset;
            ksl.seg_dir_large_offset = layout->seg_dir_large_offset;
            ksl.seg_dir_huge_offset = layout->seg_dir_huge_offset;
            ksl.total_size = layout->total_shared_size;
        } else {
            // Defensive: verify magic before using the metadata region.
            // k>0 path computes offsets locally (does not read them from
            // shm), so a wrong magic is not directly harmful today.
            // However, checking it guards against future changes that
            // might read shm fields, and catches truncated/corrupted
            // shm early with a clear diagnostic instead of a cryptic
            // SIGSEGV deep in the offset arithmetic. (TODO §1.8)
            auto* layout = reinterpret_cast<SharedLayout*>(metadata_base);
            if (layout->magic != SharedLayout::MAGIC) {
                LOG_WARN("wire_up_process: P" << k
                         << " metadata magic mismatch (stored=0x" << std::hex
                         << layout->magic << " expected=0x" << SharedLayout::MAGIC
                         << std::dec << ") — skipping wire_up");
                return;
            }
            ksl = compute_distributed_shared_region_layout<typename BackendT::AllocatorShared>(
                k, static_cast<int>(MAX_PROCESSES),
                backend_.config_.huge_slots[k],
                backend_.config_.slab_count_small[k],
                backend_.config_.slab_count_large[k]);
        }

        auto* k_help_data = reinterpret_cast<std::atomic<uint16_t>*>(
            metadata_base + ksl.help_array_offset);
        distributed_shared_ptrs_[k] = reinterpret_cast<typename BackendT::AllocatorShared*>(
            metadata_base + ksl.allocator_shared_offset);
        small_shared_ptrs_[k] = reinterpret_cast<HeapShared<Small>*>(
            metadata_base + ksl.small_shared_offset);
        large_shared_ptrs_[k] = reinterpret_cast<HeapShared<Large>*>(
            metadata_base + ksl.large_shared_offset);
        huge_shared_ptrs_[k] = reinterpret_cast<HugeShared*>(
            metadata_base + ksl.huge_shared_offset);
        distributed_owned_arrays_[k] = reinterpret_cast<ThreadArray<AllocatorOwned>*>(
            metadata_base + ksl.owned_array_offset);
        help_array_ptrs_[k] = reinterpret_cast<HelpArray*>(
            metadata_base + ksl.allocator_shared_offset + sizeof(typename BackendT::AllocatorShared));
        help_data_ptrs_[k] = k_help_data;
        // (Published registry is in a dedicated shm, not per-process
        // metadata — see init_published_registry. No per-k setup needed.)

        small_shared_ptrs_[k]->set_cross_free(k, &small_shared_ptrs_[k]->free);
        small_shared_ptrs_[k]->rank_ = k;
        small_shared_ptrs_[k]->total_processes_ = total_processes_;
        small_shared_ptrs_[k]->set_bump_bounds(
            cumulative_small_[k], cumulative_small_[k] + backend_.config_.slab_count_small[k]);

        large_shared_ptrs_[k]->set_cross_free(k, &large_shared_ptrs_[k]->free);
        large_shared_ptrs_[k]->rank_ = k;
        large_shared_ptrs_[k]->total_processes_ = total_processes_;
        large_shared_ptrs_[k]->set_bump_bounds(
            cumulative_large_[k], cumulative_large_[k] + backend_.config_.slab_count_large[k]);

        if (k != rank_ && small_shared_ptrs_[rank_]) {
            small_shared_ptrs_[rank_]->set_cross_free(k, &small_shared_ptrs_[k]->free);
            large_shared_ptrs_[rank_]->set_cross_free(k, &large_shared_ptrs_[k]->free);
        }
    }

    // Stops the process with a message when a thread id is outside this
    // process's block of MAX_NUM_CORES thread slots.
    void check_thread_slot(uint16_t thread_id, const char* where) const {
        size_t first = rank_ * num_cores_;
        if (thread_id >= COUNT_THREAD ||
            static_cast<size_t>(thread_id) - first >= MAX_NUM_CORES) {
            LOG_ERROR(where << ": thread id " << thread_id << " is outside the "
                      << MAX_NUM_CORES << " thread slots " << first << ".."
                      << first + MAX_NUM_CORES - 1 << " of process " << rank_
                      << ". Thread ids are not reused, so every thread that has"
                      << " used uballoc in this process counts toward the limit.");
        }
    }

    void ensure_thread_init() {
        if (!tl_thread_initialized_) {
            uint16_t tid = g_next_thread_id_.fetch_add(1, std::memory_order_relaxed);
            check_thread_slot(tid, "uballoc: thread limit exceeded");
            tl_thread_id_ = tid;
            tl_allocator_ptr_ = nullptr;
            tl_thread_initialized_ = true;
        }
    }

    __attribute__((noinline)) void init_thread(uint16_t thread_id) {
        check_thread_slot(thread_id, "init_thread");
        tl_thread_id_ = thread_id;
        tl_allocator_ptr_ = nullptr;
        tl_thread_initialized_ = true;
    }

    // finalize(): explicit teardown before exit. Wraps reset() (which now
    // calls uffd_uninstall()/fh_uninstall() at the START, fixing UBSE 1005
    // where g_uffd_ctor_bs_mmap was still active during shm_detach_by_name).
    // Call this before main() returns to avoid the ~GlobalAllocator
    // destructor's race with UBSE SDK's __cxa_atexit ordering (ret=20).
    void finalize() {
        reset();
    }

    void reset() {
        if (!initialized_) return;
        
        // Stop HeartbeatThread first
        stop_heartbeat_thread();

        if (reclaim_thread_) {
            bool fork_child = reclaim_thread_->stop();
            // fork_child: inherited condvar has stale __wrefs from parent's
            // waiters; destroying it would block in pthread_cond_destroy.
            // Leak the object — fork children exit via _exit() (skips dtors).
            if (fork_child)
		reclaim_thread_.release();
            else
		reclaim_thread_.reset();
        }

        // Uninstall uffd + SIGSEGV/SIGBUS handlers AFTER heartbeat/reclaim
        // threads stop (safety net retained during teardown) and BEFORE any
        // detach. uffd_uninstall munmaps the constructor(102)'s bootstrap
        // mapping (g_uffd_ctor_bs_mmap), which MUST precede
        // shm_detach_by_name in unmap_bootstrap_mapping below — otherwise
        // OBMM rejects the detach with 1005 (active mmap on device-backed
        // shm). uffd_uninstall/fh_uninstall are idempotent, so the second
        // call inside soft_reset() (end of reset()) is a no-op.
        uffd_uninstall(/*is_fork_child=*/false);
        fh_uninstall();

        // Whether THIS reset() should unlink the heap-level registry shm(s).
        // Set per-backend below, consumed after soft_reset(). See the block
        // after soft_reset() for the full rationale.
        bool registry_should_unlink = false;

        // Decrement node_proc_count BEFORE detach_all_regions /
        // cleanup_own_shms — detach_all_regions uses it to decide whether
        // to skip own regions (am_last_on_node).  This must run for BOTH
        // UBSE and POSIX: init() increments node_proc_count for both
        // backends (the fetch_add at line ~258 is not if-guarded), so
        // reset() must decrement for both.  Previously this was inside
        // the UBSE-only branch (has_reliable_unreferenced_check), leaving
        // POSIX leaking node_proc_count on every reset() — causing
        // test_ar29_multi_proc_colocation's pc_after assertion to fail
        // (node_proc_count stayed at 4 instead of dropping to 1 after 3
        // children called finalize()).
        bool am_last_on_node = false;
        if (backend_.bootstrap_block_ && backend_.my_node_index_ < MAX_PROCESSES) {
            uint32_t prev = backend_.bootstrap_block_->node_proc_count[backend_.my_node_index_]
                .fetch_sub(1, std::memory_order_acq_rel);
            am_last_on_node = (prev == 1);
        }

        if constexpr (BackendT::ShmProvider::has_reliable_unreferenced_check) {
            // UBSE: full cleanup (same as destructor, since fork children
            // call _exit which skips destructors). Must run BEFORE
            // soft_reset() clears bootstrap_block_.
            // node_proc_count was already decremented above (shared with
            // POSIX path); am_last_on_node drives registry unlink + the
            // UBSE-only wait_for_unreferenced / unlink_node_shms below.
            registry_should_unlink = am_last_on_node;

            backend_.collect_node_shm_names();
            backend_.detach_all_regions();

            // Clear bootstrap slot BEFORE munmap + detach + wait.
            // bootstrap_block_ is still valid (munmap happens in
            // unmap_bootstrap_mapping below).
            // Discovery deadlock caveat: clearing the slot before
            // wait_for_unreferenced blocks late discovery by processes
            // that haven't found us yet. This is an accepted edge case
            // — processes that already discovered us can still read
            // our data (data shms are separate from the bootstrap slot).
            // The alternative (deferring clear to after wait) creates a
            // circular dependency: detach must be after munmap (1005),
            // detach must be before wait (release own borrow), but
            // clear must be before munmap (needs valid bootstrap_block_)
            // and after wait (discovery). Can't satisfy all four.
            backend_.clear_bootstrap_slot();

            // Release own bootstrap borrow (munmap + shm_detach_by_name).
            // shm_detach_by_name MUST be after munmap (UBSE 1005 if
            // active mmap) and BEFORE wait_for_unreferenced (releases
            // own borrow so wait only blocks on OTHERS).
            std::string bs_detach_name;
            bool bs_should_detach = false;
            backend_.release_bootstrap_borrow(bs_detach_name, bs_should_detach);
            backend_.unmap_bootstrap_mapping(bs_detach_name, bs_should_detach);

            if (am_last_on_node) {
                backend_.detach_uffd_attached();
                backend_.wait_for_unreferenced();
                backend_.unlink_node_shms();
            } else {
                backend_.clear_uffd_attached();
            }
        } else {
            // POSIX path
            backend_.clear_bootstrap_slot();
            backend_.cleanup_remote_regions();
            backend_.cleanup_own_shms();
            backend_.cleanup_bootstrap_mapping();
            // P0 created the registry; only P0 unlinks the name. POSIX
            // shm_unlink only removes the name — the object lives until the
            // last fd closes, so an early-exiting P0 unlinking is safe:
            // peers with open fds keep using it, and a new P0's
            // shm_open-by-name (O_CREAT|O_EXCL) creates a fresh one. Guarding
            // by rank_==0 (not "all procs exited") avoids a non-P0 proc
            // unlinking the name mid-use (test_multi_proc_per_node: P1/P2/P3
            // exit, then a new rank 1 re-inits and must shm_open the existing
            // registry by name).
            registry_should_unlink = (rank_ == 0);
        }

        // Capture registry shm names BEFORE soft_reset() (which clears
        // heap_id_ and munmaps + close_fd's the registry chunks via
        // cleanup_published_registry). The registry is heap-level
        // (ub-<heap>-registry, no per-rank suffix), so it is NOT covered by
        // unlink_node_shms (UBSE) / cleanup_own_shms (POSIX), and P2#4's
        // registry_close→shm_close_fd removed the shm_detach_by_name that
        // previously let the UBSE daemon auto-clean the registry. Without an
        // explicit shm_unlink here the registry shm leaks across runs (ub-
        // <heap>-registry residue in ubsectl after run_examples.sh).
        //
        // Guard with registry_should_unlink (set per-backend above): the
        // registry is shared by ALL procs on the node, so an early-exiting
        // proc unlinking it would break a later proc's shm_open-by-name
        // attach (test_multi_proc_per_node: P1/P2/P3 exit, then a new rank 1
        // re-inits and attaches the registry → "rank 1 attach chunk 0
        // failed"). UBSE: only the LAST proc on the node unlinks (for UBSE
        // shm_unlink detaches the node borrow + retries delete; the daemon
        // defers the actual delete until every node's borrows are gone, so
        // cross-node peers are unaffected). POSIX: only P0 (registry creator)
        // unlinks the name (shm_unlink just removes the name; the object
        // lives until the last fd closes).
        //
        // Unlink AFTER soft_reset() so the registry is munmap'd + fd-closed
        // first — UBSE shm_unlink's shm_detach_by_name returns 1005 if an
        // active mmap/fd remains (same constraint as the bootstrap shm at
        // line ~2972). registry_should_unlink is a local captured before
        // soft_reset (which clears bootstrap_block_), so it stays valid
        // here. Only reset() (teardown) unlinks; fork-child soft_reset
        // (init() line ~157) and standalone soft_reset() (line ~2627) skip
        // it, so a fork child does NOT unlink the parent's still-live
        // registry.
        std::vector<std::string> registry_names_to_unlink;
        if (registry_should_unlink) {
            for (uint32_t c = 0; c < registry_chunk_count_; ++c) {
                registry_names_to_unlink.push_back(
                    backend_.registry_shm_name(c));
            }
        }

        backend_.release_reservation();
        soft_reset();

        for (const auto& name : registry_names_to_unlink) {
            backend_.registry_unlink(name);
        }
    }

    // Stop HeartbeatThread
    void stop_heartbeat_thread() {
        if (heartbeat_thread_) {
            bool fork_child = heartbeat_thread_->stop();
            if (fork_child)
                heartbeat_thread_.release();
            else
                heartbeat_thread_.reset();
        }
    }

    // Clear in-memory state without cleaning up shared memory.
    // Used by fork children that inherited the parent's GlobalAllocator state.
    // The parent's shms must NOT be touched — the child will re-init via init().
    void soft_reset() {
        // Stop HeartbeatThread first.
        stop_heartbeat_thread();

        if (reclaim_thread_) {
            bool fork_child = reclaim_thread_->stop();
            if (fork_child)
		reclaim_thread_.release();
            else
		reclaim_thread_.reset();
        }

        // Clear slab state so init() re-initializes from scratch.
        // Without this, fork children inherit the parent's slab pointers
        // (local_slices, segment_counts, etc.) and bump-alloc from the
        // parent's data segment, causing "own() slab already owned" errors.
        // Use in-place clearing (not construction of a temporary Slab —
        // Slab's arrays are ~10MB each, which would overflow the 8MB stack).
        small_slab_.clear();
        large_slab_.clear();

        // Disable the uffd handler and SIGSEGV handler.
        //
        // is_fork_child=false so uffd_uninstall JOINS the handler thread
        // (instead of detaching). This is critical when soft_reset() is
        // called from the main process (e.g., test_main.cpp before
        // re-init, or parent before fork): a detached thread would
        // survive into try_enable_uffd_locked(), see g_uffd_running
        // flip back to true, and race with the new handler on the same
        // uffd fd.
        //
        // For actual fork children: the parent always calls soft_reset()
        // before forking, so the child inherits a non-joinable
        // g_uffd_thread and g_uffd_active=false — uffd_uninstall skips
        // the thread and returns early. If the parent did NOT call
        // soft_reset() (unexpected), join() throws (thread doesn't
        // exist in child) and the catch-clause falls back to detach().
        //
        // On UBSE, the constructor(102)'s bootstrap mmap (g_uffd_ctor_bs_mmap)
        // lands at the SAME address as backend_.bootstrap_ptr_ (device-backed
        // mmap returns a fixed address for the same shm). uffd_uninstall()
        // munmaps g_uffd_ctor_bs_mmap — if that runs BEFORE
        // cleanup_bootstrap_mapping() (which reads bootstrap_block_), the
        // read-after-munmap SIGSEGV's (0xffffXXXX0178 race seen in test_growth
        // fork children: child inherits ctor_bs==bootstrap_ptr_, uffd_uninstall
        // munmaps it, cleanup_bootstrap_mapping then dereferences the freed
        // bootstrap_block_). Null g_uffd_ctor_bs_mmap HERE so uffd_uninstall
        // skips its munmap; cleanup_bootstrap_mapping() below owns the single
        // munmap via unmap_bootstrap_mapping(). uffd_uninstall still joins the
        // handler thread + closes the uffd fd (the parts that matter here).
        {
            void* prev = g_uffd_ctor_bs_mmap.exchange(nullptr, std::memory_order_acq_rel);
            // On POSIX (is_single_node), the constructor(102)'s read-only
            // bootstrap mmap is a SEPARATE mapping from backend_.bootstrap_ptr_
            // (both use ::mmap(nullptr,...), so the kernel assigns different
            // addresses). The backend's RW mmap is the one
            // cleanup_bootstrap_mapping → unmap_bootstrap_mapping munmaps.
            // Nulling g_uffd_ctor_bs_mmap above makes uffd_uninstall() skip its
            // ctor_bs munmap (uffd_handler.hpp ctor_bs block) → the separate
            // ctor_bs mapping would leak every soft_reset. Munmap it here.
            //
            // On UBSE, ctor_bs aliases backend_.bootstrap_ptr_ (device-backed
            // mmap returns a fixed address for the same shm); munmap-ing it
            // HERE (before cleanup_bootstrap_mapping reads bootstrap_block_)
            // reproduces the test_growth fork-child SIGSEGV (read-after-munmap
            // of bootstrap_block_). Leave it null so uffd_uninstall skips, and
            // cleanup_bootstrap_mapping owns the single aliased munmap.
            //
            // The `prev != backend_.bootstrap_ptr_` guard captures the real
            // safety condition ("only munmap if it's NOT the bootstrap_block_
            // mapping") generically: always true on POSIX (separate mmaps),
            // always false on UBSE (aliased) — so the is_single_node short-
            // circuit is redundant but documents intent and lets the compiler
            // dead-code-eliminate the branch on UBSE.
            if (prev &&
                BackendT::ShmProvider::is_single_node &&
                prev != backend_.bootstrap_ptr_) {
                ::munmap(prev, sizeof(BootstrapBlock));
            }
        }
        uffd_uninstall(/*is_fork_child=*/false);
        fh_uninstall();

        grow_fn_small().store(nullptr, std::memory_order_release);
        grow_fn_large().store(nullptr, std::memory_order_release);
        grow_fn_huge().store(nullptr, std::memory_order_release);
        grow_fn_huge_on().store(nullptr, std::memory_order_release);
        huge_slot_backing_node_fn().store(nullptr, std::memory_order_release);
        grow_fn_small_on().store(nullptr, std::memory_order_release);
        grow_fn_large_on().store(nullptr, std::memory_order_release);
        slab_backing_node_fn<Small>().store(nullptr, std::memory_order_release);
        slab_backing_node_fn<Large>().store(nullptr, std::memory_order_release);
        check_remote_fn().store(nullptr, std::memory_order_release);
        reclaim_fn_small().store(nullptr, std::memory_order_release);
        reclaim_fn_large().store(nullptr, std::memory_order_release);
        reclaim_trigger_fn().store(nullptr, std::memory_order_release);
        unlink_process_fn().store(nullptr, std::memory_order_release);
        set_reclaim_mode(ReclaimMode::ASYNC);
        reclaim_lock().store(false, std::memory_order_release);
        reclaim_creator_pid_ = 0;  // clear so init() won't misdetect fork-child
        // Reset global stats counters so re-init starts fresh.
        uballoc::reclaim_stats_enabled().store(true, std::memory_order_relaxed);
        uballoc::stats_allocated_to_app().store(0, std::memory_order_relaxed);
        uballoc::stats_freed_from_app().store(0, std::memory_order_relaxed);
        affinity_mode().store(static_cast<size_t>(AffinityMode::Strict),
                              std::memory_order_release);

        backend_.rank_ = -1;
        backend_.total_processes_ = 0;
        // munmap + (UBSE) shm_detach_by_name the bootstrap shm. soft_reset
        // previously only nulled the pointers WITHOUT munmap, leaving an
        // active mmap on the bootstrap shm. On re-init, bootstrap_join's
        // shm_try_create then hit the still-live shm (UBSE daemon returns
        // EXISTED), causing this process to attach the STALE bootstrap as
        // rank>0 instead of creating a fresh one as P0. Combined with
        // cleanup_published_registry() below (which munmaps the registry),
        // the registry shm was gone but bootstrap still carried
        // registry_ready=1 → "rank 1 attach chunk 0 failed".
        //
        // cleanup_bootstrap_mapping wraps release_bootstrap_borrow +
        // unmap_bootstrap_mapping: it decrements bootstrap_refcount and
        // only calls shm_detach_by_name when this is the last process on
        // the node (bs_prev==1), so other live processes on the same
        // node are unaffected. MUST run before heap_id_.clear() (the
        // detach_name is derived from heap_id_).
        //
        // FORK CHILD: skip cleanup_bootstrap_mapping. A fork child
        // inherits the parent's bootstrap mmap pointer, but UBSE
        // device-backed mmap is NOT accessible in the child (the device
        // fd is not inherited; accessing the inherited mapping faults
        // → 0xffffXXXX0178 SIGSEGV in release_bootstrap_borrow's
        // bootstrap_refcount fetch_sub). The child's soft_reset() +
        // init() creates a FRESH bootstrap as P0, so it does not need to
        // detach the parent's bootstrap. init_pid_ distinguishes the
        // original init process (needs detach) from a fork child (skip).
        //
        // NOTE: we do NOT call clear_bootstrap_slot() here. That clears
        // our PID from the slot table, signaling "this rank is dead" to
        // peers — appropriate for reset()/finalize() but NOT for the
        // soft_reset() re-init path, where the process will re-claim the
        // same slot. ar_pre_case_cleanup's shm_unlink already marks the
        // bootstrap for deletion; if no other process holds it, the
        // daemon frees it after our detach, and the next init() creates
        // a fresh one as P0.
        bool is_fork_child = (init_pid_ != 0 && ::getpid() != init_pid_);
        if (!is_fork_child) {
            backend_.cleanup_bootstrap_mapping();
        } else {
            // Fork child: the inherited bootstrap mmap is inaccessible
            // (UBSE device fd not inherited). Just null the pointers so
            // init() creates a fresh bootstrap without dereferencing the
            // stale one.
            backend_.bootstrap_ptr_ = nullptr;
            backend_.bootstrap_block_ = nullptr;
            backend_.bootstrap_handle_ = BackendT::INVALID_HANDLE;
        }
        backend_.heap_id_.clear();
        // Do NOT clear va_base_ / va_reserved_ here.  reset() uses them to
        // decide whether to munmap the VA reservation (release_reservation
        // checks va_reserved_).  If soft_reset clears them, a subsequent
        // reset() skips the munmap, leaving a stale ~112TB mapping that
        // exhausts all kCandidateBases in the next init()'s
        // probe_and_reserve_va (all fail with EEXIST), causing
        // create_own_region to fail with MAP_FIXED_NOREPLACE EEXIST.
        // init() always overwrites these with fresh values from
        // bootstrap_join, so leaving them stale between soft_reset and init
        // is harmless.
        backend_.bootstrap_ptr_ = nullptr;
        backend_.bootstrap_block_ = nullptr;
        backend_.bootstrap_handle_ = BackendT::INVALID_HANDLE;
        // Clear per-peer tracking arrays so the child
        // starts with a clean observation window.
        for (size_t k = 0; k < MAX_PROCESSES; ++k) {
            backend_.last_seen_heartbeat_seq_[k].store(0, std::memory_order_relaxed);
            backend_.last_heartbeat_change_ns_[k].store(0, std::memory_order_relaxed);
            backend_.metadata_regions_[k] = {};
            backend_.metadata_handles_[k] = BackendT::INVALID_HANDLE;
            for (int b = 0; b < BackendT::DATA_BRACKETS; ++b) {
                backend_.segments_[k][b].clear();
            }
            backend_.is_owner_for_process_[k] = false;
            backend_.last_seen_generation_[k] = 0;
        }
        backend_.all_attached_ = false;
        backend_.own_created_ = false;
        backend_.initialized_ = false;
        initialized_ = false;
        total_processes_ = 1;
        rank_ = 0;
        cleanup_published_registry();
        for (size_t i = 0; i < MAX_PROCESSES; ++i) {
            distributed_shared_ptrs_[i] = nullptr;
            small_shared_ptrs_[i] = nullptr;
            large_shared_ptrs_[i] = nullptr;
            huge_shared_ptrs_[i] = nullptr;
            distributed_owned_arrays_[i] = nullptr;
            help_array_ptrs_[i] = nullptr;
            help_data_ptrs_[i] = nullptr;
            // (registry_ptrs_ no longer needed — single shared registry)
            data_huge_base_ptrs_[i] = nullptr;
        }
        cumulative_small_[0] = cumulative_small_[1] = 0;
        cumulative_large_[0] = cumulative_large_[1] = 0;
        for (size_t i = 0; i < COUNT_THREAD; ++i) {
            small_owned_[i].clear();
            large_owned_[i].clear();
        }
        tl_allocator_ptr_ = nullptr;
        tl_thread_initialized_ = false;
    }

    // -----------------------------------------------------------------------
    // Fault handler: SIGSEGV-handler-based lazy-attach for remote segments.
    // -----------------------------------------------------------------------

    // Enable the SIGSEGV fault handler. After this call, if a thread
    // accesses a remote segment's VA before check_remote_segments() has
    // attached it (the eager-attach race window), the handler will mmap
    // the segment using a pre-registered device fd, and the faulting
    // instruction will re-execute successfully.
    //
    // The handler is a SAFETY NET for the race window. The primary
    // attach mechanism is still check_remote_segments() (eager). The
    // handler covers the narrow race between fd-open and mmap in the
    // eager path, plus the case where a segment's mapping was lost but
    // the fd is still open.
    //
    // For segments not yet discovered (created by another process after
    // the last check), the handler cannot help — there is no open fd.
    // Those segments are attached eagerly on the next check_remote_segments().
    //
    // Opt-in: the handler is NOT installed by default. Applications with
    // their own SIGSEGV handler (e.g., language runtimes, profilers) should
    // install theirs BEFORE calling enable_fault_handler() so uballoc sits
    // at the top of the chain and saves + chains to theirs for non-uballoc
    // faults.
    //
    // Must be called AFTER init(). Idempotent:
    // a second call returns true without re-installing — re-installing
    // would save uballoc's own handler into g_fh_old_sa, causing infinite
    // recursion on any subsequent chain. Returns true on success, false on
    // failure (e.g., sigaction failed).
    bool enable_fault_handler() {
        init();
        if (!initialized_) return false;

        std::lock_guard<std::mutex> lock(init_mutex_);
        return enable_fault_handler_locked();
    }

    // Core fault handler setup logic — caller MUST hold init_mutex_.
    // Called by enable_fault_handler() and try_enable_uffd_locked() (as
    // fallback when uffd is unavailable).
    bool enable_fault_handler_locked() {

        // Idempotency guard: if already enabled, return without
        // re-installing. A second sigaction() call would save the
        // currently-installed handler (uballoc's own fh_sigsegv_handler)
        // into g_fh_old_sa, causing infinite recursion on any later chain.
        if (g_fh_active.load(std::memory_order_acquire)) {
            return true;
        }

        // Populate signal-safe globals from backend state.
        uintptr_t va_base = backend_.va_base_;
        uintptr_t va_end = va_base + VA_RESERVATION_SIZE;
        g_fh_va_base.store(va_base, std::memory_order_release);
        g_fh_va_end.store(va_end, std::memory_order_release);

        // Set g_fh_active = true BEFORE populating the registry so that
        // fh_register_segment() is not a no-op. The signal handler is
        // NOT yet installed (fh_install is called below), so a fault
        // during registry population goes to the old handler (safe).
        // This also ensures that future attach_data_segment calls (from
        // check_remote_segments) will register their segments.
        g_fh_active.store(true, std::memory_order_release);

        // Register all currently-attached segments. These are already
        // mmaped by the eager path, so already_attached=true. If a
        // fault occurs on them (mapping was lost), the handler will
        // try to re-mmap using the cached fd.
        for (int k = 0; k < total_processes_; ++k) {
            // Metadata segments.
            if (backend_.metadata_regions_[k].address != nullptr &&
                backend_.metadata_handles_[k] != BackendT::INVALID_HANDLE) {
                fh_register_segment(
                    reinterpret_cast<uintptr_t>(backend_.metadata_regions_[k].address),
                    backend_.metadata_regions_[k].size,
                    BackendT::ShmProvider::shm_handle_fd(backend_.metadata_handles_[k]),
                    /*already_attached=*/true);
            }

            // Data segments.
            for (int b = 0; b < BackendT::DATA_BRACKETS; ++b) {
                for (size_t s = 0; s < backend_.segments_[k][b].size(); ++s) {
                    auto& seg = backend_.segments_[k][b][s];
                    if (seg.region.address && seg.region.size > 0 &&
                        seg.handle != BackendT::INVALID_HANDLE) {
                        fh_register_segment(
                            reinterpret_cast<uintptr_t>(seg.region.address),
                            seg.region.size,
                            BackendT::ShmProvider::shm_handle_fd(seg.handle),
                            /*already_attached=*/true);
                    }
                }
            }
        }

        // Install the signal handler (sigaction only — no sigaltstack)
        // AFTER the registry is populated. This ensures the handler sees
        // a fully-populated registry from the start.
        if (!fh_install()) {
            g_fh_active.store(false, std::memory_order_release);
            fh_clear_all();
            LOG_WARN("enable_fault_handler_locked: failed to install handler");
            return false;
        }

        LOG_INFO("enable_fault_handler_locked: installed SIGSEGV handler for VA region "
                 "[0x" << std::hex << va_base << ", 0x" << va_end
                 << ")" << std::dec);
        return true;
    }

    // Disable the fault handler. Restores the previous SIGSEGV handler
    // and clears the segment registry. Called automatically by soft_reset()
    // (fork children) and reset() (explicit teardown).
    void disable_fault_handler() {
        fh_uninstall();
        LOG_INFO("disable_fault_handler: uninstalled SIGSEGV handler");
    }

    // -----------------------------------------------------------------------
    // userfaultfd handler: primary lazy-attach when uffd is available.
    // -----------------------------------------------------------------------

    // Enable the userfaultfd-based fault handler. Tries uffd first; falls
    // back to the SIGSEGV handler (enable_fault_handler) if uffd is
    // unavailable (ENOSYS or EPERM). Must be called AFTER init().
    // Idempotent: returns true if uffd or SIGSEGV
    // handler is already active.
    bool enable_userfaultfd() {
        init();
        if (!initialized_) return false;

        std::lock_guard<std::mutex> lock(init_mutex_);
        return try_enable_uffd_locked();
    }

    // Core uffd setup logic — caller MUST hold init_mutex_.
    // Called by enable_userfaultfd(), do_init(), and init().
    // Idempotent: returns true if already active.
    bool try_enable_uffd_locked() {
        // Idempotency: already enabled (uffd or SIGSEGV)?
        if (g_uffd_active.load(std::memory_order_acquire)) return true;
        if (g_fh_active.load(std::memory_order_acquire)) return true;

        uintptr_t va_base = backend_.va_base_;

        // Step 2: mprotect PROT_NONE → PROT_READ|PROT_WRITE.
        // uffd requires PROT_READ|PROT_WRITE so that missing PTEs trigger
        // uffd (not SIGSEGV). MAP_NORESERVE prevents OOM for 28TB.
        if (::mprotect(reinterpret_cast<void*>(va_base),
                       VA_RESERVATION_SIZE,
                       PROT_READ | PROT_WRITE) != 0) {
            // mprotect may fail with ENOMEM if the VA range has holes
            // from a previous reset() that munmapped segments
            // (detach_all_regions + release_va_reservation).
            // Re-create the PROT_NONE reservation to repair holes,
            // then retry mprotect.
            void* p = ::mmap(reinterpret_cast<void*>(va_base),
                            VA_RESERVATION_SIZE, PROT_NONE,
                            MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED,
                            -1, 0);
            if (p != MAP_FAILED &&
                ::mprotect(reinterpret_cast<void*>(va_base),
                           VA_RESERVATION_SIZE,
                           PROT_READ | PROT_WRITE) == 0) {
                LOG_INFO("try_enable_uffd_locked: re-created VA reservation at 0x"
                         << std::hex << va_base << std::dec);
                // Mark va_reserved_ so create_own_region uses MAP_FIXED
                // (overwrites this anonymous PROT_READ|PROT_WRITE mapping
                // with the device-backed shm mapping).  Without this,
                // va_reserved_ stays false (e.g. when probe_and_reserve_va
                // exhausted all candidates due to a stale/inherited
                // mapping) and create_own_region uses MAP_FIXED_NOREPLACE,
                // which fails with EEXIST on this very mapping we just
                // created.
                backend_.va_reserved_ = true;
                backend_.va_base_ = va_base;
            } else {
                LOG_WARN("try_enable_uffd_locked: mprotect failed ("
                         << strerror(errno) << "), falling back to SIGSEGV handler");
                return enable_fault_handler_locked();
            }
        }

        // Step 3: create the uffd fd.
        int uffd = static_cast<int>(
            ::syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK));
        if (uffd < 0) {
            LOG_WARN("try_enable_uffd_locked: userfaultfd() failed ("
                      << strerror(errno) << "), falling back to SIGSEGV");
            ::mprotect(reinterpret_cast<void*>(va_base),
                       VA_RESERVATION_SIZE, PROT_NONE);
            return enable_fault_handler_locked();
        }

        // Step 4: UFFDIO_API.
        struct uffdio_api api;
        api.api = UFFD_API;
        api.features = UFFD_FEATURE_MISSING_SHMEM;
        api.ioctls = 0;
        if (::ioctl(uffd, UFFDIO_API, &api) != 0) {
            LOG_WARN("try_enable_uffd_locked: UFFDIO_API failed ("
                      << strerror(errno) << "), falling back to SIGSEGV");
            ::close(uffd);
            ::mprotect(reinterpret_cast<void*>(va_base),
                       VA_RESERVATION_SIZE, PROT_NONE);
            return enable_fault_handler_locked();
        }

        // Step 5: UFFDIO_REGISTER the entire VA reservation.
        struct uffdio_register reg;
        reg.range.start = va_base;
        reg.range.len = VA_RESERVATION_SIZE;
        reg.mode = UFFDIO_REGISTER_MODE_MISSING;
        reg.ioctls = 0;
        if (::ioctl(uffd, UFFDIO_REGISTER, &reg) != 0) {
            LOG_WARN("try_enable_uffd_locked: UFFDIO_REGISTER failed ("
                      << strerror(errno) << "), falling back to SIGSEGV");
            ::close(uffd);
            ::mprotect(reinterpret_cast<void*>(va_base),
                       VA_RESERVATION_SIZE, PROT_NONE);
            return enable_fault_handler_locked();
        }

        // Step 6: set runtime globals.
        g_uffd_fd = uffd;
        g_uffd_va_base.store(va_base, std::memory_order_release);
        g_uffd_bootstrap_ptr.store(backend_.bootstrap_block_,
                                     std::memory_order_release);
        g_uffd_heap_id.store(::strdup(backend_.heap_id_.c_str()),
                              std::memory_order_release);

        // Step 7: g_fh_active = true so fh_register_segment works.
        g_fh_active.store(true, std::memory_order_release);

        // Step 8: register all currently-attached segments in g_fh_entries.
        // These are already mmaped by the eager path. The handler needs
        // them in the registry for the fast path and for the "metadata
        // for k in g_fh_entries?" check in the DATA slow path.
        for (int k = 0; k < total_processes_; ++k) {
            if (backend_.metadata_regions_[k].address != nullptr &&
                backend_.metadata_handles_[k] != BackendT::INVALID_HANDLE) {
                fh_register_segment(
                    reinterpret_cast<uintptr_t>(
                        backend_.metadata_regions_[k].address),
                    backend_.metadata_regions_[k].size,
                    BackendT::ShmProvider::shm_handle_fd(
                        backend_.metadata_handles_[k]),
                    /*already_attached=*/true);
            }
            for (int b = 0; b < BackendT::DATA_BRACKETS; ++b) {
                for (size_t s = 0;
                     s < backend_.segments_[k][b].size(); ++s) {
                    auto& seg = backend_.segments_[k][b][s];
                    if (seg.region.address && seg.region.size > 0 &&
                        seg.handle != BackendT::INVALID_HANDLE) {
                        fh_register_segment(
                            reinterpret_cast<uintptr_t>(seg.region.address),
                            seg.region.size,
                            BackendT::ShmProvider::shm_handle_fd(seg.handle),
                            /*already_attached=*/true);
                    }
                }
            }
        }

        // Step 9: spawn the uffd handler thread.
        g_uffd_active.store(true, std::memory_order_release);
        g_uffd_running.store(true, std::memory_order_release);
        g_uffd_thread = std::thread(
            uffd_handler_thread<typename BackendT::ShmProvider>);

        // Step 10: install SIGSEGV+SIGBUS handlers as a PERMANENT SAFETY NET.
        //
        // *** MAJOR KNOWN ISSUE: UBSE VMA DESTRUCTION ***
        // The UBSE device driver DESTROYS existing mmap'd VMAs at fixed
        // addresses as a side effect of cross-process shm operations.
        // uffd CANNOT catch these faults (VMA is destroyed, not "missing
        // page"). Without the SIGSEGV handler, the process crashes.
        // The handler re-mmaps from g_fh_entries (which has the fd).
        // See fault_handler.hpp header comment for full details.
        //
        // MUST set g_fh_va_base/end BEFORE fh_install — the handler reads
        // these to decide if a fault is in our VA range.
        g_fh_va_base.store(va_base, std::memory_order_release);
        g_fh_va_end.store(va_base + VA_RESERVATION_SIZE,
                          std::memory_order_release);
        fh_install();

        LOG_INFO("try_enable_uffd_locked: installed uffd handler for VA "
                 "[0x" << std::hex << va_base << ", 0x"
                 << (va_base + VA_RESERVATION_SIZE) << ")"
                 << std::dec);
        return true;
    }

    // Disable the uffd handler. Stops the handler thread, unregisters the
    // VA range, mprotect back to PROT_NONE, closes the uffd fd. Called
    // automatically by soft_reset() (fork children) and reset() (teardown).
    void disable_userfaultfd() {
        uffd_uninstall();
        LOG_INFO("disable_userfaultfd: uninstalled uffd handler");
    }

    static bool grow_small_static() {
        return GlobalAllocator<BackendT>::get().grow_segment(0);
    }
    static bool grow_large_static() {
        return GlobalAllocator<BackendT>::get().grow_segment(1);
    }
    static bool grow_small_on_static(uint32_t node) {
        return GlobalAllocator<BackendT>::get().grow_segment(0, node);
    }
    static bool grow_large_on_static(uint32_t node) {
        return GlobalAllocator<BackendT>::get().grow_segment(1, node);
    }

    // Slab backing-node lookup, injected into Heap<B> via
    // slab_backing_node_fn<B> (node_targeted_allocation.md §6).
    static uint32_t slab_backing_small_static(SlabIndex<Small> idx) {
        auto& ga = GlobalAllocator<BackendT>::get();
        return ga.slab_backing_impl(ga.small_slab_, idx, 0);
    }
    static uint32_t slab_backing_large_static(SlabIndex<Large> idx) {
        auto& ga = GlobalAllocator<BackendT>::get();
        return ga.slab_backing_impl(ga.large_slab_, idx, 1);
    }
    template<typename B>
    uint32_t slab_backing_impl(Slab<B>& slabs, SlabIndex<B> idx, int bracket) {
        int pid = slabs.find_process(idx.get());
        // find_process returns -1 on out-of-range idx; guard before using
        // it as an array subscript (matches segment.hpp:176, heap.hpp:713).
        // node_index_of() is a public C API reachable with arbitrary ptrs.
        if (pid < 0 || pid >= static_cast<int>(MAX_PROCESSES)) return UINT32_MAX;
        size_t local_idx = idx.get() - slabs.cumulative[pid];
        auto loc = slabs.find_segment(pid, local_idx);
        if (loc.seg >= MAX_SEGMENTS) return UINT32_MAX;
        SegmentDirectory* dir = backend_.segment_directory(pid, bracket);
        if (!dir || static_cast<size_t>(loc.seg) >= MAX_SEGMENTS) return UINT32_MAX;
        // Reject unready descriptors: provider_node is zero-initialized
        // before ready is published, which would be misread as "node 0".
        if (dir->descs[loc.seg].ready.load(std::memory_order_acquire) == 0) return UINT32_MAX;
        return dir->descs[loc.seg].provider_node;
    }
    static bool grow_huge_static() {
        return GlobalAllocator<BackendT>::get().grow_segment(2);
    }
    static void unlink_process_static(int dead_pid) {
        GlobalAllocator<BackendT>::get().unlink_process_slab(dead_pid);
    }
    static bool grow_huge_on_static(uint32_t node) {
        return GlobalAllocator<BackendT>::get().grow_segment(2, node);
    }
    // Backing node of a huge slot (flat index within OUR rank's slot
    // space). Mirrors slab_backing_impl: SegmentDescriptor.provider_node.
    static uint32_t huge_slot_backing_static(size_t slot) {
        auto& ga = GlobalAllocator<BackendT>::get();
        size_t seg = slot / HUGE_SLOTS_PER_SEGMENT;
        if (seg >= MAX_SEGMENTS) return UINT32_MAX;
        SegmentDirectory* dir = ga.backend_.segment_directory(ga.rank_, 2);
        if (!dir) return UINT32_MAX;
        if (seg >= dir->count.load(std::memory_order_acquire)) return UINT32_MAX;
        if (dir->descs[seg].ready.load(std::memory_order_acquire) != 1u)
            return UINT32_MAX;
        return dir->descs[seg].provider_node;
    }

    static bool check_remote_segments_static() {
        GlobalAllocator<BackendT>::get().check_remote_segments();
        return true;
    }

    static void reclaim_small_static() {
        GlobalAllocator<BackendT>::get().backend_.check_one_segment_for_reclaim(0);
    }

    static void reclaim_large_static() {
        GlobalAllocator<BackendT>::get().backend_.check_one_segment_for_reclaim(1);
    }

    static void reclaim_trigger_static() {
        auto* rt = get().reclaim_thread_.get();
        if (rt) rt->trigger_now();
    }

    // Heartbeat write callback for HeartbeatThread.
    static void write_heartbeat_static() {
        GlobalAllocator<BackendT>::get().backend_.write_heartbeat();
    }

    static void scan_all_segments_static() {
        GlobalAllocator<BackendT>::get().scan_all_segments_impl();
    }

    static uint64_t compute_reclaim_deadline_static() {
        return GlobalAllocator<BackendT>::get().backend_.compute_next_reclaim_deadline_ns();
    }

    // Shared lock for scan_all_segments and check_remote_segments.
    // Uses atomic flag instead of std::mutex — fork-safe because
    // soft_reset() clears the flag (no inherited locked state).
    static std::atomic<bool>& reclaim_lock() {
        static std::atomic<bool> locked{false};
        return locked;
    }

    // Try to acquire reclaim lock (non-blocking).
    bool try_reclaim_lock() {
        bool expected = false;
        return reclaim_lock().compare_exchange_strong(
            expected, true, std::memory_order_acq_rel, std::memory_order_acquire);
    }

    void release_reclaim_lock() {
        reclaim_lock().store(false, std::memory_order_release);
    }

    void scan_all_segments_impl() {
        if (!try_reclaim_lock()) return;
        // collect() does only state checks — microsecond-level lock hold.
        auto actions = backend_.scan_all_segments_collect();
        release_reclaim_lock();
        // execute() does the slow I/O (munmap, shm_unlink, shm_exists)
        // without holding reclaim_lock, so check_remote_segments and purge
        // don't block.
        backend_.scan_all_segments_execute(actions);
    }

    void purge() {
        init();
        // Block until reclaim_lock is available — purge is user-called and
        // must not race with background scan.
        acquire_reclaim_lock_blocking();
        backend_.return_segment_purge();
        release_reclaim_lock();
    }

    ReturnStats return_stats() {
        init();
        ReturnStats stats = backend_.return_stats();

        return stats;
    }

    // Collect defrag hints — live allocations in slabs with
    // occupancy < threshold. The application should relocate these
    // (malloc + memcpy + fix refs + free) to consolidate sparse slabs.
    std::vector<DefragHint> defrag_hints(double threshold, size_t max_hints = SIZE_MAX) {
        init();
        std::vector<DefragHint> hints;
        hints.reserve(std::min(max_hints, static_cast<size_t>(1024)));

        collect_defrag_hints<Small>(
            small_slab_, small_data_, small_shared_ptrs_[rank_],
            SegmentLayout<Small>::virtual_slabs_per_segment(),
            threshold, max_hints, hints);

        if (hints.size() < max_hints) {
            collect_defrag_hints<Large>(
                large_slab_, large_data_, large_shared_ptrs_[rank_],
                SegmentLayout<Large>::virtual_slabs_per_segment(),
                threshold, max_hints - hints.size(), hints);
        }

        return hints;
    }

    // Template helper — traverse SlabLocal array, find low-occupancy
    // slabs, enumerate live blocks (BitSet bit=0), generate hints.
    template<typename B>
    void collect_defrag_hints(Slab<B>& slabs, Data<B>& data,
                              HeapShared<B>* shared,
                              size_t sps,
                              double threshold, size_t max_hints,
                              std::vector<DefragHint>& hints) {
        if (!shared) return;

        for (uint32_t seg = 0; seg < slabs.segment_counts[rank_]; ++seg) {
            if (hints.size() >= max_hints) return;
            auto& slice = slabs.local_slices[rank_][seg];
            auto* base = slice.data();
            if (!base) continue;

            // Use per-segment slab_count (not sps)
            size_t seg_slab_count = slabs.seg_slab_counts_[rank_][seg];
            if (seg_slab_count == 0) seg_slab_count = sps;

            for (size_t i = 0; i < seg_slab_count; ++i) {
                SlabLocal<B>& sl = base[i];

                // Skip detached slabs (being reclaimed)
                if (sl.detached.load(std::memory_order_relaxed) != 0) continue;

                uint8_t class_idx = sl.class_.load(std::memory_order_relaxed);
                if (class_idx == 0) continue;  // skip uninit slabs
                auto cls_opt = B::from_index(class_idx);
                if (!cls_opt) continue;
                B class_ = *cls_opt;

                size_t total_blocks = class_.count();
                if (total_blocks == 0) continue;

                size_t free_blocks = sl.free.len();
                size_t used_blocks = total_blocks - free_blocks;
                double occupancy = (double)used_blocks / total_blocks;

                // Only collect from low-occupancy slabs that have live blocks
                if (occupancy >= threshold || used_blocks == 0) continue;

                // Enumerate live blocks (BitSet: bit=1 means free, bit=0 means used)
                // We need to find blocks where the bit is NOT set (used).
                for (size_t row = 0; row < B::BitSetType::SIZE_DATA; ++row) {
                    uint64_t bits = sl.free.dense[row];
                    if (bits == ~0ULL) continue;  // all free, skip

                    for (size_t col = 0; col < 64; ++col) {
                        if (bits & (1ULL << col)) continue;  // this block is free

                        // This block is used → generate hint
                        size_t block_index = row * 64 + col;
                        if (block_index >= total_blocks) break;

                        SlabIndex<B> slab_idx(slabs.segment_global_start(rank_, seg) + i);
                        auto offset_opt = data.from_block(class_, slab_idx,
                            Bit(u6(static_cast<uint8_t>(col)),
                                u6(static_cast<uint8_t>(row))));
                        if (!offset_opt) continue;
                        void* ptr = reinterpret_cast<void*>(
                            reinterpret_cast<char*>(data.base_) + offset_opt->get());

                        hints.push_back({ptr, class_.size(), occupancy});
                        if (hints.size() >= max_hints) return;
                    }
                }
            }
        }
    }

    // Ladder segment size function.
    // Returns the actual slab_count (after compute cap) so that
    // requested_slabs == compute(requested_slabs).slab_count.
    // This avoids confusion where create_data_segment logs a different
    // slabs value than grow_segment.
    static size_t segment_ladder_slab_count(size_t slab_size, size_t sps, uint32_t seg_idx) {
        size_t requested;
        if (seg_idx == 0)      requested = std::max(size_t(1), sps / 32);  // ~4MB
        else if (seg_idx == 1) requested = std::max(size_t(1), sps / 8);   // ~16MB
        else if (seg_idx == 2) requested = std::max(size_t(1), sps / 2);   // ~64MB
        else                   requested = sps;                              // 128MB full
        // Return compute().slab_count so requested == actual
        (void)slab_size;  // slab_size not used; compute uses B::SLAB_SIZE internally
        return requested;
    }

    // Cumulative slab count for the first seg_count segments.
    // Reads from seg_slab_counts_ (clamped slab_count) to match the
    // actual bump allocation ranges (which use sl.slab_count, not sps).
    size_t cumulative_slab_count(int bracket, uint32_t seg_count) {
        if (seg_count == 0) return 0;
        size_t total = 0;
        if (bracket == 0) {
            for (uint32_t i = 0; i < seg_count && i < MAX_SEGMENTS; ++i) {
                size_t sc = small_slab_.seg_slab_counts_[rank_][i];
                total += (sc > 0) ? sc : small_slab_.slabs_per_segment_;
            }
        } else if (bracket == 1) {
            for (uint32_t i = 0; i < seg_count && i < MAX_SEGMENTS; ++i) {
                size_t sc = large_slab_.seg_slab_counts_[rank_][i];
                total += (sc > 0) ? sc : large_slab_.slabs_per_segment_;
            }
        }
        return total;
    }

    // Frontier-forward drain (node_targeted_allocation.md §7): atomically
    // advance the bump frontier to the new segment's start; any skipped
    // virgin range is linked and pushed onto this rank's global free stack
    // (one chain push) so nothing is stranded. Replaces the previous
    // unconditional store — for plain growth (frontier exhausted) the drain
    // is empty and the CAS is equivalent; for node-targeted growth the
    // frontier may sit mid-segment and the skipped range is salvaged.
    // Runs under the growing_ serialization inside grow_segment.
    template<typename B>
    void frontier_forward_drain(HeapShared<B>* shared, Slab<B>& slabs,
                                ThreadId id, size_t global_start) {
        const uint64_t desired = SlabIndex<B>(global_start).internal();
        uint64_t old_raw = shared->bump_raw.load(std::memory_order_acquire);
        if (old_raw == 0) {
            // Uninitialized frontier (not expected post-init) — plain store.
            shared->bump_raw.store(desired, std::memory_order_release);
            return;
        }
        for (;;) {
            uint64_t cur = old_raw;
            if (shared->bump_raw.compare_exchange_strong(cur, desired,
                    std::memory_order_acq_rel, std::memory_order_acquire)) {
                break;
            }
            old_raw = cur;  // a concurrent bump moved the frontier — retry
        }
        SlabIndex<B> old_idx = SlabIndex<B>::unpack(old_raw);
        if (old_idx.get() < global_start) {
            // Drain [old_idx, global_start): link the chain and push it
            // onto this rank's global free stack. Concurrent bumpers are
            // excluded from the range by construction (any fetch_add inside
            // it would have failed our CAS).
            DistributedHelpArray* help = distributed_shared_ptrs_[rank_]
                ? &distributed_shared_ptrs_[rank_]->help : nullptr;
            slabs.link(id, old_idx, SlabIndex<B>(global_start), std::nullopt);
            shared->free.push(id, slabs, old_idx,
                              SlabIndex<B>(global_start - 1), help);
            LOG_INFO("frontier_forward_drain: " << (global_start - old_idx.get())
                     << " virgin slabs -> global free stack");
        }
        // old > global_start (over-run past the new start after a failed
        // bump): the CAS rolls it back; the over-run advance never handed
        // anything out, so there is nothing to drain.
    }

    bool grow_segment(int bracket, uint32_t provider_node = BackendT::kNodeDefault) {
        if (bracket == 0) {
            size_t sps = SegmentLayout<Small>::virtual_slabs_per_segment();
            size_t max_slabs = SegmentLayout<Small>::compute(sps).slab_count;
            uint32_t seg_count = small_shared_ptrs_[rank_]->segment_count_.load(std::memory_order_relaxed);

            size_t requested = segment_ladder_slab_count(Small::SLAB_SIZE, max_slabs, seg_count);
            // Use compute().slab_count so create_data_segment sees the
            // actual number of slabs (compute may cap it to fit target size).
            requested = SegmentLayout<Small>::compute(requested).slab_count;
            auto res = backend_.create_data_segment(0, requested, provider_node);
            if (is_err(res)) return false;
            int seg_idx = unwrap(res);

            char* seg_base = static_cast<char*>(backend_.data_address(rank_, 0, seg_idx));
            auto sl = SegmentLayout<Small>::compute(requested);
            small_slab_.register_segment(rank_, seg_idx,
                sl.slab_local_ptr(seg_base), sl.slab_remote_ptr(seg_base),
                sl.slab_count);

            // Eager touch — fault in the new segment's first data page
            // BEFORE enabling bump. Ensures uffd handler attaches the segment's
            // shm before any bump() returns a slab index in this segment.
            {
                volatile char touch = *(seg_base + sl.data_offset);
                (void)touch;
            }

            size_t global_start = cumulative_small_[rank_] + cumulative_slab_count(0, seg_count);
            ensure_thread_init();
            frontier_forward_drain(small_shared_ptrs_[rank_], small_slab_,
                                   ThreadId(tl_thread_id_), global_start);
            small_shared_ptrs_[rank_]->bump_end_atomic_.store(
                global_start + sl.slab_count, std::memory_order_release);
            small_shared_ptrs_[rank_]->segment_count_.fetch_add(1, std::memory_order_release);

            LOG_INFO("grow_segment: small seg=" << seg_idx << " slabs=" << sl.slab_count
                     << " bump_start=" << global_start << " bump_end=" << global_start + sl.slab_count);
            check_remote_segments();
            return true;
        } else if (bracket == 1) {
            size_t sps = SegmentLayout<Large>::virtual_slabs_per_segment();
            size_t max_slabs = SegmentLayout<Large>::compute(sps).slab_count;
            uint32_t seg_count = large_shared_ptrs_[rank_]->segment_count_.load(std::memory_order_relaxed);

            size_t requested = segment_ladder_slab_count(Large::SLAB_SIZE, max_slabs, seg_count);
            requested = SegmentLayout<Large>::compute(requested).slab_count;
            auto res = backend_.create_data_segment(1, requested, provider_node);
            if (is_err(res)) return false;
            int seg_idx = unwrap(res);

            char* seg_base = static_cast<char*>(backend_.data_address(rank_, 1, seg_idx));
            auto sl = SegmentLayout<Large>::compute(requested);
            large_slab_.register_segment(rank_, seg_idx,
                sl.slab_local_ptr(seg_base), sl.slab_remote_ptr(seg_base),
                sl.slab_count);

            // Eager touch (same as Small)
            {
                volatile char touch = *(seg_base + sl.data_offset);
                (void)touch;
            }

            size_t global_start = cumulative_large_[rank_] + cumulative_slab_count(1, seg_count);
            ensure_thread_init();
            frontier_forward_drain(large_shared_ptrs_[rank_], large_slab_,
                                   ThreadId(tl_thread_id_), global_start);
            large_shared_ptrs_[rank_]->bump_end_atomic_.store(
                global_start + sl.slab_count, std::memory_order_release);
            large_shared_ptrs_[rank_]->segment_count_.fetch_add(1, std::memory_order_release);

            LOG_INFO("grow_segment: large seg=" << seg_idx << " slabs=" << sl.slab_count
                     << " bump_start=" << global_start << " bump_end=" << global_start + sl.slab_count);
            check_remote_segments();
            return true;
        } else {
            // Huge keeps uniform 128MB segments (HUGE_SLOTS_PER_SEGMENT).
            // Unlike Small/Large, Huge slots are addressed as a flat array
            // (base + slot * SLAB_SIZE) which assumes contiguous data across
            // segments at 128MB VA boundaries. Ladder segments would break
            // this flat addressing since slots 2+ would land outside the
            // first segment's 4MB shm range.
            auto res = backend_.create_data_segment(2, HUGE_SLOTS_PER_SEGMENT, provider_node);
            if (is_err(res)) return false;

            huge_shared_ptrs_[rank_]->segment_count_.fetch_add(1, std::memory_order_release);

            LOG_INFO("grow_segment: huge seg=" << unwrap(res));
            check_remote_segments();
            return true;
        }
    }

    // Blocking acquire of reclaim_lock for cold paths that MUST NOT skip.
    // Used by check_remote_segments and purge — both are cold paths where
    // skipping causes free leaks or state races. Blocks until reclaim_lock
    // is available. Lock hold is microsecond-level (only collect runs under
    // it; I/O executes outside).
    void acquire_reclaim_lock_blocking() {
        while (!try_reclaim_lock()) {
            std::this_thread::yield();
        }
    }

    void check_remote_segments() {
        // Cold path: MUST NOT skip (skipping causes free drops and missed
        // peer discovery). Block until reclaim_lock is available.
        acquire_reclaim_lock_blocking();

        backend_.attach_new_processes();

        for (int k = 0; k < total_processes_; ++k) {
            if (k == rank_) continue;
            // If attach_new_processes released Pk's metadata (slot cleared by
            // a normal/abnormal exit of Pk, or claim_rank reclaimed the slot),
            // the per-rank shared pointers (small/large/huge/help) still point
            // at the now-munmapped metadata. Clear them so the
            // `if (small_shared_ptrs_[k] != nullptr) continue` fast path below
            // does not skip Pk forever, and wire_up_process(k) re-runs when a
            // new process reclaims slot k. (The published registry is now a
            // heap-level shared region, not a per-rank pointer, so it is not
            // touched here — it is torn down by cleanup_published_registry.)
            if (small_shared_ptrs_[k] != nullptr &&
                backend_.metadata_address(k) == nullptr) {
                small_shared_ptrs_[k] = nullptr;
                large_shared_ptrs_[k] = nullptr;
                huge_shared_ptrs_[k] = nullptr;
                help_array_ptrs_[k] = nullptr;
                help_data_ptrs_[k] = nullptr;
            }
            if (small_shared_ptrs_[k] != nullptr) continue;
            if (backend_.metadata_address(k) == nullptr) continue;
            wire_up_process(k);
            if (help_array_ptrs_[k] && help_data_ptrs_[k]) {
                distributed_shared_ptrs_[rank_]->set_slice(
                    k, help_array_ptrs_[k], help_data_ptrs_[k]);
            }
        }

        backend_.check_remote_segments();

        for (int k = 0; k < total_processes_; ++k) {
            if (k == rank_) continue;
            for (int b = 0; b < 2; ++b) {
                int known = (b == 0) ? static_cast<int>(small_slab_.segment_counts[k])
                                      : static_cast<int>(large_slab_.segment_counts[k]);
                int available = static_cast<int>(backend_.segments_[k][b].size());
                for (int s = known; s < available; ++s) {
                    char* seg_base = static_cast<char*>(backend_.data_address(k, b, s));
                    if (!seg_base) continue;
                    auto* dir = backend_.segment_directory(k, b);
                    size_t actual_slab_count = (dir && s < static_cast<int>(MAX_SEGMENTS))
                        ? dir->descs[s].slab_count : 0;
                    if (actual_slab_count == 0) {
                        actual_slab_count = (b == 0)
                            ? backend_.config_.slab_count_small[k]
                            : backend_.config_.slab_count_large[k];
                    }
                    if (b == 0) {
                        auto sl = SegmentLayout<Small>::compute(actual_slab_count);
                        small_slab_.register_segment(k, s,
                            sl.slab_local_ptr(seg_base), sl.slab_remote_ptr(seg_base),
                            sl.slab_count);
                    } else {
                        auto sl = SegmentLayout<Large>::compute(actual_slab_count);
                        large_slab_.register_segment(k, s,
                            sl.slab_local_ptr(seg_base), sl.slab_remote_ptr(seg_base),
                            sl.slab_count);
                    }
                }
            }
        }

        release_reclaim_lock();
    }

    Allocator<void, void>& current_allocator() {
        // Fork-child detection is in init() (covers all entry points:
        // malloc/free/publish/lookup/init_thread). No getpid() here
        // to keep the hot path syscall-free. (PR #25 P2-2/P3)
        init();
        ensure_thread_init();
        if (!tl_allocator_ptr_) {
            uint16_t tid = tl_thread_id_;
            tl_allocator_ptr_ = new Allocator<void, void>;
            Huge huge_obj(huge_shared_ptrs_[rank_], huge_data_,
                         data_huge_base_,
                         ThreadId(tid),
                         huge_shared_ptrs_.data(),
                         data_huge_base_ptrs_.data(),
                         total_processes_, rank_);
            // Enable dynamic slots layout: point to the 4MB slots array
            // reserved in metadata (MAX_HUGE_SLOTS = 524288 = 1TB cap).
            // Previously shared_layout was never set, so get_slots() used
            // HugeShared::slots[1024] (fixed, 2GB cap).
            {
                auto dyn_sl = compute_distributed_shared_region_layout<
                    typename BackendT::AllocatorShared>(
                    0, static_cast<int>(MAX_PROCESSES), 0, 0, 0);
                huge_obj.shared_layout.slots_count = MAX_HUGE_SLOTS;
                huge_obj.shared_layout.slots_offset =
                    dyn_sl.huge_slots_offset - dyn_sl.huge_shared_offset;
                huge_obj.shared_layout.hint_offset = offsetof(HugeShared, hint);
            }
            tl_allocator_ptr_->init_distributed(
                static_cast<DistributedAllocatorShared*>(distributed_shared_ptrs_[rank_]),
                distributed_owned_arrays_[rank_],
                Heap<Small>(small_shared_ptrs_[rank_], &small_owned_[tid],
                            &small_slab_, &small_data_),
                Heap<Large>(large_shared_ptrs_[rank_], &large_owned_[tid],
                            &large_slab_, &large_data_),
                std::move(huge_obj),
                rank_, total_processes_, num_cores_);

            tl_allocator_ptr_->focus(ThreadId(tid));
        }
        return *tl_allocator_ptr_;
    }

    void* malloc(size_t size) {
        return current_allocator().allocate(size);
    }

    // Node-targeted allocation (node_targeted_allocation.md §5).
    void* malloc_on(size_t size, uint32_t node_index, NodeFallback fallback) {
        return current_allocator().allocate_on(size, node_index, fallback);
    }

    // The caller's own (logical) node index.
    uint32_t node_index_local() {
        return backend_.my_node_index();
    }

    // Logical backing node of an allocation (SegmentDescriptor.provider_node
    // of the segment). UINT32_MAX for non-uballoc pointers, huge
    // allocations of a remote rank whose metadata is not mapped locally,
    // or unknown segments.
    uint32_t node_index_of(const void* ptr) {
        if (!ptr || !initialized_) return UINT32_MAX;
        auto& a = current_allocator();

        auto so = a.small.checked_pointer_to_offset(const_cast<void*>(ptr));
        if (so) {
            if (!a.small.slabs) return UINT32_MAX;
            SlabIndex<Small> idx = a.small.data->into_index(*so);
            return slab_backing_impl(*a.small.slabs, idx, 0);
        }
        auto lo = a.large.checked_pointer_to_offset(const_cast<void*>(ptr));
        if (lo) {
            if (!a.large.slabs) return UINT32_MAX;
            SlabIndex<Large> idx = a.large.data->into_index(*lo);
            return slab_backing_impl(*a.large.slabs, idx, 1);
        }
        // Huge (v1.1): our rank's flat slot space. The check is relative to
        // our own region base and bounded by the active slot window
        // (MAX_HUGE_SLOTS x 2 MB, equal to PROCESS_STRIDE_HUGE), so a pointer
        // inside our window cannot belong to another rank.
        {
            uintptr_t off = reinterpret_cast<uintptr_t>(ptr)
                - reinterpret_cast<uintptr_t>(a.huge.region_base);
            if (off < MAX_HUGE_SLOTS * HugeSize::SLAB_SIZE) {
                auto fn = huge_slot_backing_node_fn().load(
                    std::memory_order_acquire);
                if (!fn) return UINT32_MAX;
                return fn(static_cast<size_t>(off / HugeSize::SLAB_SIZE));
            }
        }
        return UINT32_MAX;  // foreign pointer (or un-mapped remote rank)
    }

    // CC: locate the segment backing `ptr` and return its coherence_flags
    // (COHERENCE_NC / COHERENCE_CC). Returns UINT32_MAX when the pointer is
    // not a uballoc allocation, the owning rank's metadata is not mapped
    // locally, or the descriptor is not ready/CRC-invalid. Mirrors
    // node_index_of's Small/Large/Huge dispatch but returns coherence_flags
    // (with CRC validation via segment_directory's ready+CRC check) instead
    // of provider_node. This is the safety-gate primitive for the cache
    // maintenance API: NC segments must be rejected (the node-killer lesson).
    uint32_t segment_coherence_of(const void* ptr) {
        if (!ptr || !initialized_) return UINT32_MAX;
        auto& a = current_allocator();

        auto so = a.small.checked_pointer_to_offset(const_cast<void*>(ptr));
        if (so) {
            if (!a.small.slabs) return UINT32_MAX;
            SlabIndex<Small> idx = a.small.data->into_index(*so);
            return slab_coherence_impl(*a.small.slabs, idx, 0);
        }
        auto lo = a.large.checked_pointer_to_offset(const_cast<void*>(ptr));
        if (lo) {
            if (!a.large.slabs) return UINT32_MAX;
            SlabIndex<Large> idx = a.large.data->into_index(*lo);
            return slab_coherence_impl(*a.large.slabs, idx, 1);
        }
        // Huge: use checked_pointer_to_offset which handles cross-rank pointers
        // (iterates all ranks' huge region bases). The segment's coherence lives
        // in the OWNING rank's segment directory (Huge slots are flat-indexed
        // within the owning rank's window). The old code only checked OUR rank's
        // window — cross-rank huge pointers (e.g. P1 calling cache_invalidate on
        // P0's published huge data) returned UINT32_MAX, and the safety gate
        // rejected the call even though the segment is CC.
        auto ho = a.huge.checked_pointer_to_offset(const_cast<void*>(ptr));
        if (ho) {
            int owner = ho->owner_pid;
            uint64_t offset = ho->offset;
            size_t slot = static_cast<size_t>(offset / HugeSize::SLAB_SIZE);
            size_t seg_idx = slot / HUGE_SLOTS_PER_SEGMENT;
            if (seg_idx >= MAX_SEGMENTS) return UINT32_MAX;
            SegmentDirectory* dir = backend_.segment_directory(owner, 2);
            if (!dir) return UINT32_MAX;
            if (seg_idx >= dir->count.load(std::memory_order_acquire)) return UINT32_MAX;
            if (dir->descs[seg_idx].ready.load(std::memory_order_acquire) != 1u)
                return UINT32_MAX;
            if (dir->descs[seg_idx].crc32 != dir->descs[seg_idx].compute_checksum())
                return UINT32_MAX;
            return dir->descs[seg_idx].coherence_flags;
        }
        return UINT32_MAX;
    }

    template<typename B>
    uint32_t slab_coherence_impl(Slab<B>& slabs, SlabIndex<B> idx, int bracket) {
        int pid = slabs.find_process(idx.get());
        if (pid < 0 || pid >= static_cast<int>(MAX_PROCESSES)) return UINT32_MAX;
        size_t local_idx = idx.get() - slabs.cumulative[pid];
        auto loc = slabs.find_segment(pid, local_idx);
        if (loc.seg >= MAX_SEGMENTS) return UINT32_MAX;
        SegmentDirectory* dir = backend_.segment_directory(pid, bracket);
        if (!dir || static_cast<size_t>(loc.seg) >= MAX_SEGMENTS) return UINT32_MAX;
        if (dir->descs[loc.seg].ready.load(std::memory_order_acquire) != 1u)
            return UINT32_MAX;
        // CRC guards coherence_flags (it is in the CRC span); a CRC mismatch
        // means the descriptor is being written or corrupt — treat as unknown.
        if (dir->descs[loc.seg].crc32 != dir->descs[loc.seg].compute_checksum())
            return UINT32_MAX;
        return dir->descs[loc.seg].coherence_flags;
    }

    // CC: application-managed cache maintenance — writer side.
    // Cleans cache lines covering [ptr, ptr+len) to Point of Coherency
    // (dc cvac + dsb sy) so a peer reader (after its own invalidate) observes
    // the writes. PROTOCOL: call AFTER the release store (write data → store
    // flag → cache_writeback), matching the library's internal order — so the
    // freshly-stored flag is flushed to PoC along with the payload. Calling
    // writeback before the store leaves the store dirty in cache, invisible
    // to the peer. SAFETY GATE: the segment backing `ptr` MUST be CC —
    // calling this on an NC segment is rejected (returns false) because NC
    // segments are strongly consistent and explicit cache maintenance is
    // unnecessary AND unsafe (the node-killer lesson: flushing NC lines can
    // corrupt peer state). The explicit API is the only sanctioned path.
    // Returns true on success, false if rejected (NC/foreign ptr/not init).
    bool cache_writeback(void* ptr, size_t len) {
        if (!ptr || len == 0) return false;
        if (!initialized_) return false;
        uint32_t coh = segment_coherence_of(ptr);
        if (coh == UINT32_MAX) {
            static thread_local uint64_t reject_count = 0;
            if ((++reject_count & 0x3FF) == 1) {
                LOG_WARN("cache_writeback: ptr=" << ptr
                         << " not a known uballoc allocation (or metadata unavailable) — rejected"
                         << " (suppressed " << (reject_count - 1) << " duplicate warnings)");
            }
            return false;
        }
        if (coh != SegmentDescriptor::COHERENCE_CC) {
            static thread_local uint64_t reject_count = 0;
            if ((++reject_count & 0x3FF) == 1) {
                LOG_WARN("cache_writeback: ptr=" << ptr
                         << " is on an NC segment (coherence_flags=" << coh
                         << ") — rejected (NC is strongly consistent; explicit"
                         << " maintenance is unsafe and unnecessary.)"
                         << " (suppressed " << (reject_count - 1) << " duplicate warnings)");
            }
            return false;
        }
        cache_writeback_inner(ptr, len);
        return true;
    }

    // CC: application-managed cache maintenance — reader side.
    // Clean+invalidate cache lines covering [ptr, ptr+len) (dc civac + dsb sy)
    // so the next read fetches fresh data from the Point of Coherency. The
    // caller MUST NOT have written to [ptr, ptr+len) (or any byte sharing a
    // 64B cache line with it) since the last cache_writeback — dc civac first
    // cleans dirty lines to PoC, which would clobber a peer's published data
    // with the caller's stale dirty copy ("lost update"). SAFETY GATE: same
    // as cache_writeback — CC segments only, NC rejected.
    bool cache_invalidate(void* ptr, size_t len) {
        if (!ptr || len == 0) return false;
        if (!initialized_) return false;
        uint32_t coh = segment_coherence_of(ptr);
        if (coh == UINT32_MAX) {
            static thread_local uint64_t reject_count = 0;
            if ((++reject_count & 0x3FF) == 1) {
                LOG_WARN("cache_invalidate: ptr=" << ptr
                         << " not a known uballoc allocation (or metadata unavailable) — rejected"
                         << " (suppressed " << (reject_count - 1) << " duplicate warnings)");
            }
            return false;
        }
        if (coh != SegmentDescriptor::COHERENCE_CC) {
            static thread_local uint64_t reject_count = 0;
            if ((++reject_count & 0x3FF) == 1) {
                LOG_WARN("cache_invalidate: ptr=" << ptr
                         << " is on an NC segment (coherence_flags=" << coh
                         << ") — rejected (NC is strongly consistent; explicit"
                         << " maintenance is unsafe and unnecessary.)"
                         << " (suppressed " << (reject_count - 1) << " duplicate warnings)");
            }
            return false;
        }
        cache_invalidate_inner(ptr, len);
        return true;
    }

    // Combined malloc+publish: allocates `size` bytes and publishes the pointer
    // under `type_id` in one call. On publish failure, the allocation is freed
    // and nullptr is returned.
    //
    // Race condition note: the pointer is published before the caller has a
    // chance to initialize the memory. Callers that need data-readiness sync
    // must use an application-level ready flag stored in the published region
    // itself (e.g., publish a struct with an atomic `ready` field, set the
    // field after this call returns, and have lookers spin on it).
    void* malloc(size_t size, uint32_t type_id) {
        void* ptr = malloc(size);
        if (!ptr) return nullptr;
        int slot = publish(ptr, size, type_id);
        if (slot < 0) {
            free(ptr);
            LOG_WARN("malloc(size, type_id): publish failed for type_id=" << type_id
                     << ", freed allocation at " << ptr);
            return nullptr;
        }
        LOG_DEBUG("malloc(size, type_id): allocated " << size << " bytes at " << ptr
                  << " published as type_id=" << type_id << " slot=" << slot);
        return ptr;
    }

    void free(void* ptr) {
        if (!ptr) return;
        current_allocator().free(ptr);
    }

    void* realloc(void* ptr, size_t size) {
        return current_allocator().realloc(ptr, size);
    }

    // Returns the usable size of the allocation at `ptr`.
    // This is the size class (slab/slot) size, which may be >= the
    // originally requested size (internal fragmentation).
    // Returns 0 for nullptr or unrecognized pointers.
    size_t usable_size(void* ptr) {
        if (!ptr) return 0;
        return current_allocator().class_size(ptr);
    }

    void* data_small_base() { return reinterpret_cast<char*>(small_data_.offset_to_pointer<char>(Offset<Small>(Small::SLAB_SIZE))); }
    void* data_large_base() { return reinterpret_cast<char*>(large_data_.offset_to_pointer<char>(Offset<Large>(Large::SLAB_SIZE))); }

    char* get_data_huge_base() {
        return data_huge_base_;
    }

    void* memalign(size_t size, size_t alignment) {
        // Validate alignment: must be power-of-2 and >= 1.
        // Non-power-of-2 makes the ~(alignment-1) mask meaningless (UB).
        // alignment=0 is invalid (division by zero in mask).
        // Unlike glibc which accepts alignment < sizeof(void*), we allow
        // any power-of-2 >= 1 (1/2/4/8/...) — the allocator's smallest
        // block is 8 bytes so sub-pointer alignments are harmless.
        // (PR #25 P3: removed sizeof(void*) minimum to match glibc behavior)
        if (alignment == 0 ||
            (alignment & (alignment - 1)) != 0) {
            LOG_WARN("memalign: invalid alignment=" << alignment
                     << " (must be power-of-2 and >= 1)");
            return nullptr;
        }

        // Overflow check: size + alignment - 1 must not wrap.
        if (size > SIZE_MAX - alignment + 1) {
            LOG_WARN("memalign: size+alignment overflow, size=" << size
                     << " alignment=" << alignment);
            return nullptr;
        }
        size_t aligned_size = size + alignment - 1;

        void* ptr = current_allocator().allocate(aligned_size);
        if (!ptr) return nullptr;

        uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
        uintptr_t aligned = (addr + alignment - 1) & ~(alignment - 1);
        return reinterpret_cast<void*>(aligned);
    }

    // ------------------------------------------------------------------
    // Million-type-id published registry (million_type_id_registry.md).
    // ------------------------------------------------------------------

    void init_published_registry() {
        if (!backend_.bootstrap_block_) return;

        if (rank_ == 0) {
            const char* env = std::getenv("UBALLOC_MAX_TYPE_ID");
            uint64_t cap = DEFAULT_MAX_TYPE_ID;
            if (env) {
                // strtoul (not atol): UBALLOC_MAX_TYPE_ID is a non-negative
                // entry count. Using unsigned avoids the -Wsign-compare when
                // checking against the capacity ceiling, and strtoul reports
                // parse errors via errno (atol silently returns 0 on garbage).
                errno = 0;
                char* end = nullptr;
                unsigned long v = std::strtoul(env, &end, 10);
                // The real ceiling is the VA-reserved capacity
                // (REGISTRY_MAX_CHUNKS * REGISTRY_CHUNK_ENTRIES), NOT
                // uint32_t's range: a value above the VA ceiling passes a
                // 0xFFFFFFFF check but then registry_chunk_count_ exceeds
                // REGISTRY_MAX_CHUNKS → init returns with registry_entries_
                // null → every publish/lookup silently fails cluster-wide
                // with only a single error log. Clamp at the real ceiling
                // and fall back to the default on overflow instead.
                constexpr uint64_t kMaxCap =
                    static_cast<uint64_t>(REGISTRY_MAX_CHUNKS) *
                    static_cast<uint64_t>(REGISTRY_CHUNK_ENTRIES);
                if (end != env && *end == '\0' && v > 0 &&
                    static_cast<uint64_t>(v) <= kMaxCap) {
                    cap = static_cast<uint64_t>(v);
                } else if (end != env && *end == '\0' && v > kMaxCap) {
                    LOG_WARN("UBALLOC_MAX_TYPE_ID=" << v
                             << " exceeds VA reservation ceiling " << kMaxCap
                             << " (REGISTRY_MAX_CHUNKS * REGISTRY_CHUNK_ENTRIES)"
                             << ", falling back to default " << DEFAULT_MAX_TYPE_ID);
                } else {
                    LOG_WARN("UBALLOC_MAX_TYPE_ID invalid, using default");
                }
            }
            backend_.bootstrap_block_->registry_max_type_id.store(
                cap, std::memory_order_release);
            if (cc_mode_enabled().load(std::memory_order_relaxed)) {
                cache_writeback_inner(&backend_.bootstrap_block_->registry_max_type_id,
                                      sizeof(backend_.bootstrap_block_->registry_max_type_id));
            }
        }

        uint64_t cap = 0;
        for (int i = 0; i < 30000; ++i) {
            if (cc_mode_enabled().load(std::memory_order_relaxed)) {
                cache_invalidate_inner(&backend_.bootstrap_block_->registry_max_type_id,
                                       sizeof(backend_.bootstrap_block_->registry_max_type_id));
            }
            cap = backend_.bootstrap_block_->registry_max_type_id.load(
                std::memory_order_acquire);
            if (cap > 0) break;
            ::usleep(1000);
        }
        if (cap == 0) {
            LOG_ERROR("init_published_registry: P0 did not publish capacity");
            return;
        }
        registry_max_type_id_ = cap;

        // Split into chunks of one chip block each (128 MiB), mapped
        // contiguously at REGISTRY_OFFSET so the flat direct-index
        // arithmetic in publish/lookup is unchanged.
        const size_t entry_bytes =
            static_cast<size_t>(cap) * sizeof(PublishedEntryV2);
        registry_chunk_count_ = static_cast<uint32_t>(
            (entry_bytes + REGISTRY_CHUNK_BYTES - 1) / REGISTRY_CHUNK_BYTES);
        if (registry_chunk_count_ == 0) registry_chunk_count_ = 1;
        if (registry_chunk_count_ > REGISTRY_MAX_CHUNKS) {
            LOG_ERROR("init_published_registry: capacity " << cap
                      << " exceeds VA reservation (max chunks "
                      << REGISTRY_MAX_CHUNKS << ")");
            registry_chunk_count_ = 0;
            return;
        }
        uintptr_t registry_va = backend_.va_base_ + REGISTRY_OFFSET;

        if (rank_ == 0) {
            for (uint32_t c = 0; c < registry_chunk_count_; ++c) {
                size_t chunk_bytes = std::min(
                    REGISTRY_CHUNK_BYTES,
                    entry_bytes - static_cast<size_t>(c) * REGISTRY_CHUNK_BYTES);
                // Round to 2 MiB (the UBSE shm granularity; POSIX is
                // unaffected — the file is simply created this size) and clamp
                // to the provider minimum (UBSE rejects creates below 4 MB);
                // mapping more than needed is harmless — the flat index
                // arithmetic only touches the first chunk_bytes of a chunk.
                size_t eff = std::max(
                    static_cast<size_t>((chunk_bytes + 0x1FFFFFULL) & ~0x1FFFFFULL),
                    static_cast<size_t>(BackendT::ShmProvider::min_shm_size));
                std::string name = backend_.registry_shm_name(c);
                auto res = backend_.shm_try_create_registry(name, eff);
                if (is_err(res)) {
                    auto err = unwrap_err(res);
                    if (err.kind == ErrorKind::ShmExists) {
                        // Existing registry shm: almost always a stale leftover
                        // from a crashed/killed prior run whose bootstrap slot 0
                        // this P0 just reclaimed. Attach AND zero it — stale
                        // entries (dead owners' publishes) would otherwise make
                        // this P0's publish() CAS(expected=0) fail on every
                        // type_id a dead process once owned, surfacing as
                        // std::bad_alloc from shm_new (this broke
                        // stl_full_shm_example after a crashed prior run).
                        //
                        // The review's P2#3 concern — zeroing wipes LIVE peers'
                        // publishes in the "rank 0 reclaimed while peers still
                        // publish" recovery scenario — is real but rare, and
                        // not reliably distinguishable from a stale leftover
                        // cross-node: a SIGKILLed cross-node peer's metadata shm
                        // persists, so is_rank_alive false-positives it as
                        // alive, and we'd skip zeroing and still hit the CAS
                        // failure. The correct fix for that recovery case is
                        // "peers re-publish on detecting rank-0 reclaim" (a
                        // future enhancement); until then we zero
                        // unconditionally, matching the pre-rewrite behavior
                        // (which is what made stl_full_shm_example pass).
                        LOG_WARN("init_published_registry: existing shm, "
                                 "attaching and zeroing stale registry");
                        res = backend_.shm_attach_registry(name);
                    }
                    if (is_err(res)) {
                        LOG_ERROR("init_published_registry: chunk " << c
                                  << " create/attach failed");
                        cleanup_published_registry();
                        return;
                    }
                }
                auto& ch = registry_chunks_[c];
                ch.handle = unwrap(res);
                ch.bytes = eff;
                void* mapped = ::mmap(
                    reinterpret_cast<void*>(
                        registry_va + static_cast<uintptr_t>(c) * REGISTRY_CHUNK_BYTES),
                    eff, PROT_READ | PROT_WRITE,
                    MAP_SHARED | MAP_FIXED,  // over our own PROT_NONE reservation
                    backend_.registry_handle_fd(ch.handle), 0);
                if (mapped == MAP_FAILED) {
                    LOG_ERROR("init_published_registry: mmap chunk " << c
                              << " failed errno=" << errno);
                    backend_.registry_close(ch.handle);
                    ch.handle = BackendT::INVALID_HANDLE;
                    ch.bytes = 0;
                    cleanup_published_registry();
                    return;
                }
                ch.mapping = mapped;
                // Zero the chunk. On a fresh exclusive create this is cheap
                // insurance (the shm is already zero by allocation). On an
                // existing-shm attach this clears stale entries from a crashed
                // prior run (see the ShmExists comment above).
                std::memset(mapped, 0, eff);
            }
            registry_entries_ = reinterpret_cast<PublishedEntryV2*>(
                registry_chunks_[0].mapping);
            backend_.bootstrap_block_->registry_ready.store(
                1, std::memory_order_release);
            if (cc_mode_enabled().load(std::memory_order_relaxed)) {
                cache_writeback_inner(&backend_.bootstrap_block_->registry_ready,
                                      sizeof(backend_.bootstrap_block_->registry_ready));
                cache_writeback_inner(&backend_.bootstrap_block_->registry_max_type_id,
                                      sizeof(backend_.bootstrap_block_->registry_max_type_id));
            }
            LOG_INFO("init_published_registry: P0 created, capacity=" << cap
                     << " chunks=" << registry_chunk_count_);
        } else {
            for (int i = 0; i < 30000; ++i) {
                if (cc_mode_enabled().load(std::memory_order_relaxed)) {
                    cache_invalidate_inner(&backend_.bootstrap_block_->registry_ready,
                                           sizeof(backend_.bootstrap_block_->registry_ready));
                }
                if (backend_.bootstrap_block_->registry_ready.load(
                        std::memory_order_acquire) == 1) break;
                ::usleep(1000);
            }
            if (cc_mode_enabled().load(std::memory_order_relaxed)) {
                cache_invalidate_inner(&backend_.bootstrap_block_->registry_ready,
                                       sizeof(backend_.bootstrap_block_->registry_ready));
            }
            if (backend_.bootstrap_block_->registry_ready.load(
                    std::memory_order_acquire) != 1) {
                LOG_ERROR("init_published_registry: P0 registry not ready");
                return;
            }

            for (uint32_t c = 0; c < registry_chunk_count_; ++c) {
                size_t chunk_bytes = std::min(
                    REGISTRY_CHUNK_BYTES,
                    entry_bytes - static_cast<size_t>(c) * REGISTRY_CHUNK_BYTES);
                size_t eff = std::max(
                    static_cast<size_t>((chunk_bytes + 0x1FFFFFULL) & ~0x1FFFFFULL),
                    static_cast<size_t>(BackendT::ShmProvider::min_shm_size));
                std::string name = backend_.registry_shm_name(c);
                auto res = backend_.shm_attach_registry(name);
                if (is_err(res)) {
                    LOG_ERROR("init_published_registry: rank " << rank_
                              << " attach chunk " << c << " failed");
                    cleanup_published_registry();
                    return;
                }
                auto& ch = registry_chunks_[c];
                ch.handle = unwrap(res);
                ch.bytes = eff;
                void* mapped = ::mmap(
                    reinterpret_cast<void*>(
                        registry_va + static_cast<uintptr_t>(c) * REGISTRY_CHUNK_BYTES),
                    eff, PROT_READ | PROT_WRITE,
                    MAP_SHARED | MAP_FIXED,
                    backend_.registry_handle_fd(ch.handle), 0);
                if (mapped == MAP_FAILED) {
                    LOG_ERROR("init_published_registry: mmap chunk " << c
                              << " failed errno=" << errno);
                    backend_.registry_close(ch.handle);
                    ch.handle = BackendT::INVALID_HANDLE;
                    ch.bytes = 0;
                    cleanup_published_registry();
                    return;
                }
                ch.mapping = mapped;
            }
            registry_entries_ = reinterpret_cast<PublishedEntryV2*>(
                registry_chunks_[0].mapping);
            LOG_INFO("init_published_registry: rank " << rank_
                     << " attached " << registry_chunk_count_ << " chunk(s)");
        }
    }

    void cleanup_published_registry() {
        for (uint32_t c = 0; c < REGISTRY_MAX_CHUNKS; ++c) {
            auto& ch = registry_chunks_[c];
            if (ch.mapping) {
                ::munmap(ch.mapping, ch.bytes);
                ch.mapping = nullptr;
            }
            if (ch.handle != BackendT::INVALID_HANDLE) {
                backend_.registry_close(ch.handle);
                ch.handle = BackendT::INVALID_HANDLE;
            }
            ch.bytes = 0;
        }
        registry_entries_ = nullptr;
        registry_max_type_id_ = 0;
        registry_chunk_count_ = 0;
        cleanup_interleave_table();
    }

    void cleanup_interleave_table() {
        if (iv_table_) {
            ::munmap(iv_table_, iv_table_bytes_);
            iv_table_ = nullptr;
            iv_table_bytes_ = 0;
        }
        if (iv_table_handle_ != BackendT::INVALID_HANDLE) {
            backend_.shm_close_iv(iv_table_handle_);
            iv_table_handle_ = BackendT::INVALID_HANDLE;
        }
        for (auto& m : iv_mapped_) m.store(false, std::memory_order_relaxed);
    }

    // ---- Interleaved allocations (interleave.hpp) --------------------------
    // The caller holds iv_mutex_.

    char* iv_data_base() const {
        return reinterpret_cast<char*>(backend_.va_base_ + INTERLEAVE_OFFSET + INTERLEAVE_TABLE_VA);
    }

    // Maps the table in this process. With `create` set, the table is
    // created when no process has created it yet.
    bool ensure_interleave_table_locked(bool create) {
        if (iv_table_) return true;
        if (!backend_.va_base_) return false;

        using Handle = typename BackendT::ShmHandle;
        const std::string name = backend_.iv_table_name();
        const size_t bytes = BackendT::round_up_shm_size(sizeof(InterleaveTable));
        Result<Handle> res = Error(ErrorKind::Shm, "not attempted");
        bool fresh = false;
        if (create) {
            res = backend_.shm_try_create_iv(name, bytes, 0);
            if (is_err(res) && unwrap_err(res).kind != ErrorKind::ShmExists) {
                LOG_WARN("interleave: cannot create the table " << name);
                return false;
            }
            fresh = !is_err(res);
        }
        if (!fresh) {
            res = backend_.shm_attach_iv(name);
            if (is_err(res)) {
                LOG_WARN("interleave: table " << name << " not found");
                return false;
            }
        }
        Handle handle = unwrap(res);
        void* mapped = ::mmap(reinterpret_cast<void*>(backend_.va_base_ + INTERLEAVE_OFFSET), bytes,
                              PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED,
                              BackendT::ShmProvider::shm_handle_fd(handle), 0);
        if (mapped == MAP_FAILED) {
            LOG_WARN("interleave: mmap of the table failed, errno=" << errno);
            backend_.shm_close_iv(handle);
            return false;
        }
        iv_table_ = static_cast<InterleaveTable*>(mapped);
        iv_table_bytes_ = bytes;
        iv_table_handle_ = handle;
        if (fresh) std::memset(mapped, 0, sizeof(InterleaveTable));
        return true;
    }

    // Index of the ready allocation that holds `ptr`, or INTERLEAVE_MAX_ALLOCS.
    uint32_t iv_find_locked(const void* ptr) {
        const uint64_t x = static_cast<uint64_t>(
            reinterpret_cast<const char*>(ptr) - iv_data_base());
        for (uint32_t s = 0; s < INTERLEAVE_MAX_ALLOCS; ++s) {
            InterleaveEntry& e = iv_table_->entries[s];
            if (e.state.load(std::memory_order_acquire) != IV_READY) continue;
            if (cc_mode_enabled().load(std::memory_order_relaxed)) {
                cache_invalidate_inner(&e, sizeof(e));
            }
            if (x >= e.offset && x - e.offset < e.size) return s;
        }
        return INTERLEAVE_MAX_ALLOCS;
    }

    // Maps every piece of the allocation at its address in this process.
    bool iv_map_entry_locked(uint32_t slot) {
        if (iv_mapped_[slot].load(std::memory_order_acquire)) return true;
        InterleaveEntry& e = iv_table_->entries[slot];
        if (cc_mode_enabled().load(std::memory_order_relaxed)) {
            cache_invalidate_inner(&e, sizeof(e));
        }
        char* data = iv_data_base();
        const uint64_t pieces = iv_pieces_per_object(e);
        for (uint32_t k = 0; k < e.nobjects; ++k) {
            const std::string name = backend_.iv_object_name(e.first_object + k);
            auto res = backend_.shm_attach_iv_blocks(name);
            if (is_err(res)) {
                LOG_WARN("interleave: cannot attach " << name << " (allocation " << slot << ")");
                return false;
            }
            auto blocks = unwrap(res);
            if (blocks.block_size < e.piece || blocks.block_size % e.piece != 0) {
                LOG_WARN("interleave: " << name << " has blocks of " << blocks.block_size
                         << " bytes, which do not hold pieces of " << e.piece << " bytes");
                backend_.shm_close_blocks(blocks);
                return false;
            }
            const uint64_t pieces_per_block = blocks.block_size / e.piece;
            bool ok = true;
            for (size_t b = 0; ok && b < blocks.fds.size(); ++b) {
                for (uint64_t j = 0; j < pieces_per_block; ++j) {
                    const uint64_t q = b * pieces_per_block + j;
                    if (q >= pieces) break;
                    void* va = iv_piece_address(data, e, q, k);
                    void* p = ::mmap(va, e.piece, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED,
                                     blocks.fds[b], j * static_cast<off_t>(e.piece));
                    if (p == MAP_FAILED) {
                        LOG_WARN("interleave: mmap of a piece of " << name << " failed: "
                                 << strerror(errno));
                        ok = false;
                        break;
                    }
                }
            }
            backend_.shm_close_blocks(blocks);
            if (!ok) return false;
        }
        iv_mapped_[slot].store(true, std::memory_order_release);
        return true;
    }

    // Deletes objects first_object .. first_object + count - 1.
    void iv_unlink_objects(uint64_t first_object, uint32_t count) {
        for (uint32_t k = 0; k < count; ++k) {
            backend_.iv_unlink(backend_.iv_object_name(first_object + k));
        }
    }

    // Frees slot `slot`.
    void iv_release_locked(uint32_t slot) {
        iv_mapped_[slot].store(false, std::memory_order_relaxed);
        iv_table_->entries[slot].state.store(IV_FREE, std::memory_order_release);
    }

    // Allocates `size` bytes in the interleaved region, backed alternately
    // by the listed nodes piece by piece (interleave.hpp). A node is a
    // logical node index as for malloc_on, or UINT32_MAX for this node.
    // `piece_size` 0 selects INTERLEAVE_DEFAULT_PIECE; any other value must
    // divide one 128 MB block (a power of two from one page to 128 MB). The
    // range is a multiple of node_count x piece_size and at least `size`.
    // Returns nullptr when the nodes cannot provide the memory.
    void* malloc_interleaved(size_t size, uint32_t type_id, const uint32_t* nodes,
                             size_t node_count, size_t piece_size = 0) {
        init();
        if (!initialized_ || !nodes || node_count == 0 || size == 0 || node_count > 64) return nullptr;
        if (piece_size == 0) piece_size = INTERLEAVE_DEFAULT_PIECE;
        // A piece lies inside one 128 MB block of an object, so it must
        // divide the block.
        if (piece_size < SIZE_PAGE || piece_size % SIZE_PAGE != 0 ||
            SEGMENT_VA_SIZE % piece_size != 0) {
            LOG_WARN("malloc_interleaved: piece size must divide " << SEGMENT_VA_SIZE
                     << " bytes and be a multiple of " << SIZE_PAGE);
            return nullptr;
        }
        std::lock_guard<std::mutex> guard(iv_mutex_);
        if (!ensure_interleave_table_locked(true)) return nullptr;

        uint32_t slot = INTERLEAVE_MAX_ALLOCS;
        for (uint32_t s = 0; s < INTERLEAVE_MAX_ALLOCS; ++s) {
            uint32_t expected = IV_FREE;
            if (iv_table_->entries[s].state.compare_exchange_strong(expected, IV_BUILDING)) {
                slot = s;
                break;
            }
        }
        if (slot == INTERLEAVE_MAX_ALLOCS) {
            LOG_WARN("malloc_interleaved: the table of interleaved allocations is full");
            return nullptr;
        }

        const uint64_t group = static_cast<uint64_t>(node_count) * piece_size;
        const uint64_t pieces = (size + group - 1) / group;   // pieces per object
        const uint64_t range = pieces * group;
        const uint64_t object_size = pieces * piece_size;
        // Object names come from a counter that never repeats, so a new
        // allocation never meets objects of an earlier one that could not
        // be deleted.
        const uint64_t first_object = iv_table_->next_object_id.fetch_add(node_count);

        bool ok = true;
        uint32_t created = 0;
        for (uint32_t k = 0; ok && k < node_count; ++k) {
            const uint32_t node = (nodes[k] == UINT32_MAX) ? backend_.my_node_index() : nodes[k];
            uint32_t provider_slot = 0;
            if (node != backend_.my_node_index()) {
                provider_slot = backend_.node_slot_id_of(node);
                if (provider_slot == 0) {
                    LOG_WARN("malloc_interleaved: no live rank on node " << node);
                    ok = false;
                    break;
                }
            }
            const std::string name = backend_.iv_object_name(first_object + k);
            auto res = backend_.shm_try_create_iv(name, object_size, provider_slot);
            if (is_err(res)) {
                LOG_WARN("malloc_interleaved: cannot create " << name << " on node " << node);
                ok = false;
                break;
            }
            backend_.shm_close_iv(unwrap(res));
            ++created;
        }
        if (!ok) {
            iv_unlink_objects(first_object, created);
            iv_release_locked(slot);
            return nullptr;
        }

        // The range is taken only now, so that a failed allocation leaves
        // the region untouched.
        const uint64_t offset = iv_table_->next_offset.fetch_add(range, std::memory_order_relaxed);
        if (range > INTERLEAVE_DATA_VA_SIZE || offset > INTERLEAVE_DATA_VA_SIZE - range) {
            LOG_WARN("malloc_interleaved: " << range << " bytes do not fit in the interleaved region");
            iv_unlink_objects(first_object, created);
            iv_release_locked(slot);
            return nullptr;
        }

        InterleaveEntry& e = iv_table_->entries[slot];
        e.nobjects = static_cast<uint32_t>(node_count);
        e.size = range;
        e.piece = static_cast<uint32_t>(piece_size);
        e.owner_rank = static_cast<uint32_t>(rank_);
        e.offset = offset;
        e.first_object = first_object;
        if (cc_mode_enabled().load(std::memory_order_relaxed)) {
            cache_writeback_inner(&e, sizeof(e));
        }
        e.state.store(IV_READY, std::memory_order_release);

        if (!iv_map_entry_locked(slot)) {
            iv_unlink_objects(first_object, created);
            iv_release_locked(slot);
            return nullptr;
        }
        void* ptr = iv_data_base() + offset;
        if (type_id != 0 && publish(ptr, static_cast<size_t>(range), type_id) < 0) {
            LOG_WARN("malloc_interleaved: publishing type id " << type_id << " failed");
        }
        return ptr;
    }

    // Maps the interleaved allocation published under `type_id` in this
    // process and returns its address; nullptr when it is not found or
    // cannot be mapped.
    void* map_interleaved(uint32_t type_id) {
        init();
        if (!initialized_) return nullptr;
        PublishedInfo info = lookup_by_type(type_id);
        if (info.owner_process < 0 || !info.address) return nullptr;
        return map_interleaved(info.address);
    }

    // Maps the interleaved allocation that holds `ptr` in this process.
    void* map_interleaved(const void* ptr) {
        init();
        if (!initialized_ || !ptr) return nullptr;
        std::lock_guard<std::mutex> guard(iv_mutex_);
        if (!ensure_interleave_table_locked(false)) return nullptr;
        const uint32_t slot = iv_find_locked(ptr);
        if (slot == INTERLEAVE_MAX_ALLOCS || !iv_map_entry_locked(slot)) return nullptr;
        return const_cast<void*>(ptr);
    }

    // Deletes an interleaved allocation: unpublishes it, removes its pieces
    // from this process and deletes its objects. Other processes must have
    // stopped using the range; the objects stay until they have.
    bool free_interleaved(void* ptr) {
        init();
        if (!initialized_ || !ptr) return false;
        std::lock_guard<std::mutex> guard(iv_mutex_);
        if (!iv_table_) return false;
        const uint32_t slot = iv_find_locked(ptr);
        if (slot == INTERLEAVE_MAX_ALLOCS) return false;
        InterleaveEntry& e = iv_table_->entries[slot];
        uint32_t expected = IV_READY;
        if (!e.state.compare_exchange_strong(expected, IV_DELETING)) return false;
        const uint32_t nobjects = e.nobjects;
        const uint64_t first_object = e.first_object;
        const uint64_t offset = e.offset;
        const uint64_t size = e.size;
        unpublish(ptr);
        if (iv_mapped_[slot].load(std::memory_order_relaxed)) {
            ::mmap(iv_data_base() + offset, static_cast<size_t>(size), PROT_NONE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        }
        iv_unlink_objects(first_object, nobjects);
        iv_release_locked(slot);
        return true;
    }

    int publish(void* ptr, size_t size, uint32_t type_id) {
        init();
        if (!initialized_ || total_processes_ <= 1) return -1;
        if (!registry_entries_ || type_id >= registry_max_type_id_) return -1;

        // The meta word packs the address as a 60-bit offset from va_base
        // (PUBLISHED_ADDR_MASK = (1<<60)-1) plus a 3-bit owner and the active
        // bit. A pointer outside the reserved VA range [va_base, va_base +
        // VA_RESERVATION_SIZE) would produce an offset whose high bits overlap
        // the owner/active fields, silently corrupting them (a dead owner's
        // entry could read as a live different owner, defeating the
        // is_rank_alive check in lookup_by_type).
        //
        // For real DATA pointers (size > 0) we fail fast: reject the publish.
        // For size == 0 the publish is a sentinel/signal whose address is never
        // dereferenced (e.g. stl_full_shm_example's TYPE_P1_DONE signal,
        // historically `publish((void*)1, 0, ...)`): mask the offset to 60
        // bits so the owner/active fields stay clean (the stored address is
        // garbage but nothing dereferences it), and allow it. Always masking
        // is a no-op for in-VA pointers (the offset already fits in 60 bits).
        uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
        uintptr_t va_base = backend_.va_base_;
        bool in_va = (addr >= va_base &&
                      addr - va_base <
                          static_cast<uintptr_t>(VA_RESERVATION_SIZE));
        if (!in_va && size > 0) {
            LOG_WARN("publish: ptr=0x" << std::hex << addr
                     << " outside reserved VA range [0x" << va_base << ", 0x"
                     << (va_base + VA_RESERVATION_SIZE)
                     << "), size=" << size << " > 0 — rejecting (bad data "
                     << "pointer)" << std::dec);
            return -1;
        }
        uint64_t addr_offset =
            static_cast<uint64_t>(addr - va_base) & PUBLISHED_ADDR_MASK;

        uint64_t claimed = addr_offset
            | (static_cast<uint64_t>(rank_) << PUBLISHED_OWNER_SHIFT);
        uint64_t expected = 0;
        if (!registry_entries_[type_id].meta.compare_exchange_strong(
                expected, claimed,
                std::memory_order_acq_rel, std::memory_order_acquire)) {
            return publish_conflict_cleanup(ptr, size, type_id, expected);
        }

        registry_entries_[type_id].size.store(size, std::memory_order_relaxed);
        registry_entries_[type_id].meta.store(
            claimed | PUBLISHED_ACTIVE_BIT, std::memory_order_release);
#ifdef __aarch64__
        if (cc_mode_enabled().load(std::memory_order_relaxed)) {
            void* meta_addr = &registry_entries_[type_id].meta;
            void* size_addr = &registry_entries_[type_id].size;
            asm volatile("dc cvac, %0" : : "r"(meta_addr) : "memory");
            asm volatile("dc cvac, %0" : : "r"(size_addr) : "memory");
            asm volatile("dsb sy" ::: "memory");
        }
#endif

        return static_cast<int>(type_id);
    }

    int publish_conflict_cleanup(void* ptr, size_t size,
                                 uint32_t type_id, uint64_t stale_meta) {
        int owner = static_cast<int>(
            (stale_meta & PUBLISHED_OWNER_MASK) >> PUBLISHED_OWNER_SHIFT);
        if (owner == rank_) return -1;

        if (backend_.bootstrap_block_ && owner >= 0 &&
            owner < static_cast<int>(MAX_PROCESSES)) {
            int32_t pid = backend_.bootstrap_block_->slots[owner].pid.load(
                std::memory_order_acquire);
            if (pid != 0 && ::kill(pid, 0) == -1 && errno == ESRCH) {
                uint64_t expected = stale_meta;
                if (registry_entries_[type_id].meta.compare_exchange_strong(
                        expected, 0,
                        std::memory_order_acq_rel, std::memory_order_acquire)) {
                    LOG_INFO("publish: reclaimed type_id " << type_id
                             << " from dead rank " << owner);
                    return publish(ptr, size, type_id);
                }
            }
        }
        return -1;
    }

    bool unpublish_by_type(uint32_t type_id) {
        if (!initialized_ || !registry_entries_) return false;
        if (type_id >= registry_max_type_id_) return false;

        uint64_t m = registry_entries_[type_id].meta.load(
            std::memory_order_acquire);
        if (!(m & PUBLISHED_ACTIVE_BIT)) return false;

        int owner = static_cast<int>(
            (m & PUBLISHED_OWNER_MASK) >> PUBLISHED_OWNER_SHIFT);
        if (owner != rank_) return false;

        registry_entries_[type_id].meta.store(0, std::memory_order_release);
        return true;
    }

    bool unpublish(void* ptr) {
        return unpublish(ptr, rank_);
    }

    bool unpublish(void* ptr, int owner_pid) {
        if (!ptr || !initialized_ || !registry_entries_) return false;

        for (uint32_t id = 0; id < registry_max_type_id_; ++id) {
            uint64_t m = registry_entries_[id].meta.load(
                std::memory_order_acquire);
            if (!(m & PUBLISHED_ACTIVE_BIT)) continue;

            int owner = static_cast<int>(
                (m & PUBLISHED_OWNER_MASK) >> PUBLISHED_OWNER_SHIFT);
            if (owner != owner_pid) continue;

            void* addr = reinterpret_cast<void*>(
                backend_.va_base_ + (m & PUBLISHED_ADDR_MASK));
            if (addr == ptr) {
                registry_entries_[id].meta.store(0, std::memory_order_release);
                return true;
            }
        }
        return false;
    }

    PublishedInfo lookup_by_address(void* ptr) {
        init();
        PublishedInfo result;
        if (!ptr || !initialized_ || !registry_entries_) return result;

        for (uint32_t id = 0; id < registry_max_type_id_; ++id) {
            uint64_t m = registry_entries_[id].meta.load(
                std::memory_order_acquire);
            if (!(m & PUBLISHED_ACTIVE_BIT)) continue;

            void* addr = reinterpret_cast<void*>(
                backend_.va_base_ + (m & PUBLISHED_ADDR_MASK));
            if (addr == ptr) {
                result.address = addr;
                result.size = registry_entries_[id].size.load(
                    std::memory_order_relaxed);
                result.type_id = id;
                result.owner_process = static_cast<int>(
                    (m & PUBLISHED_OWNER_MASK) >> PUBLISHED_OWNER_SHIFT);
                return result;
            }
        }
        return result;
    }

    PublishedInfo lookup_by_type(uint32_t type_id) {
        init();
        PublishedInfo result;
        if (!initialized_ || !registry_entries_) return result;
        if (type_id >= registry_max_type_id_) return result;

#ifdef __aarch64__
        if (cc_mode_enabled().load(std::memory_order_relaxed)) {
            void* meta_addr = &registry_entries_[type_id].meta;
            void* size_addr = &registry_entries_[type_id].size;
            asm volatile("dc civac, %0" : : "r"(meta_addr) : "memory");
            asm volatile("dc civac, %0" : : "r"(size_addr) : "memory");
        }
#endif
        uint64_t m = registry_entries_[type_id].meta.load(
            std::memory_order_acquire);
        if (!(m & PUBLISHED_ACTIVE_BIT)) {
            // Inactive type: still call check_remote_segments() so that a
            // process blocked in lookup_by_type_blocking() periodically
            // releases imports on lender segments the lender has already
            // detached (ready=0 in the segment directory). Without this,
            // the lender's shm_delete returns 1024 (ATTACH_USING) because
            // this node's import_desc_cnt stays > 0, deadlocking the
            // lender's reclaim/purge loop. AR-19 called check_remote_segments()
            // on the UNOWNED path; the V2 registry rewrite dropped it.
            check_remote_segments();
            return result;
        }

        int owner = static_cast<int>(
            (m & PUBLISHED_OWNER_MASK) >> PUBLISHED_OWNER_SHIFT);

        // Honor the V1 contract "publisher exits → consumer lookup returns
        // not-found (owner_process == -1)": the V2 registry rewrite dropped
        // owner-liveness checking, so a dead publisher's entry (never lazily
        // cleared until someone re-publishes the same type_id) would let a
        // consumer dereference a now-detached/deleted shm address → SIGSEGV.
        // V1 cleared this via per-rank published_registry_ptrs_ on metadata
        // detach; V2 has no per-rank ptr, so check the slot's pid directly.
        if (!backend_.is_rank_alive(owner)) {
            check_remote_segments();
            return result;  // owner dead/not-present → not-found (owner_process==-1)
        }

        // Ensure the owner's data segments are attached before the
        // caller dereferences the returned pointer.
        if (owner != rank_) {
            check_remote_segments();
        }

        result.address = reinterpret_cast<void*>(
            backend_.va_base_ + (m & PUBLISHED_ADDR_MASK));
        result.size = registry_entries_[type_id].size.load(
            std::memory_order_relaxed);
        result.type_id = type_id;
        result.owner_process = owner;
        return result;
    }

    // Blocking variant of lookup_by_type. Polls every 100ms until the type_id
    // is found or the timeout expires. A negative timeout_ms means wait
    // forever. Returns PublishedInfo with owner_process >= 0 on success, or
    // an empty PublishedInfo (owner_process == -1) on timeout.
    PublishedInfo lookup_by_type_blocking(uint32_t type_id, int timeout_ms = -1) {
        constexpr int POLL_INTERVAL_MS = 100;
        int elapsed = 0;
        while (true) {
            PublishedInfo info = lookup_by_type(type_id);
            if (info.owner_process >= 0) return info;
            if (timeout_ms >= 0 && elapsed >= timeout_ms) {
                LOG_DEBUG("lookup_by_type_blocking(" << type_id << "): timeout after "
                          << elapsed << "ms");
                return info;
            }
            ::usleep(POLL_INTERVAL_MS * 1000);
            elapsed += POLL_INTERVAL_MS;
        }
    }

    void unlink_process(int dead_pid) {
        // Range guard: dead_pid indexes std::array<..., MAX_PROCESSES> members
        // below. This is a public API (and unlink_process_slab is also reached
        // via the unlink_process_fn callback), so an out-of-range pid is UB,
        // not an internal invariant. Reject it early, matching find_process's
        // pid<0 → return -1 contract. (PR #25 P2)
        if (dead_pid < 0 || dead_pid >= static_cast<int>(MAX_PROCESSES)) {
            LOG_WARN("unlink_process: dead_pid " << dead_pid
                     << " out of range [0, " << MAX_PROCESSES << ") — ignoring");
            return;
        }
        backend_.unlink_process_shms(dead_pid);
        // unlink_process_shms now calls unlink_process_slab() via the
        // unlink_process_fn callback, so slab metadata is cleared there.
        // The shared_ptrs_ cleanup below is still needed for the GlobalAllocator's
        // own bookkeeping (the callback only clears Slab metadata).
        distributed_shared_ptrs_[dead_pid] = nullptr;
        small_shared_ptrs_[dead_pid] = nullptr;
        large_shared_ptrs_[dead_pid] = nullptr;
        huge_shared_ptrs_[dead_pid] = nullptr;
        distributed_owned_arrays_[dead_pid] = nullptr;
        help_array_ptrs_[dead_pid] = nullptr;
        help_data_ptrs_[dead_pid] = nullptr;
    }

    // Clear slab metadata for a dead process. Called via unlink_process_fn
    // callback from unlink_process_shms (backend layer). Does NOT touch
    // cumulative[] — SlabIndex encoding depends on cumulative staying
    // stable (find_process uses binary search on cumulative). Instead,
    // local_slices/remote_slices for the dead pid are zeroed so that
    // free_offset's base_==nullptr guard catches any stale offset and
    // LOG_WARN-skips it (preventing both SIGSEGV and silent reuse).
    // segment_counts and seg_slab_counts are zeroed so find_segment
    // reports 0 segments for the dead pid.
    void unlink_process_slab(int dead_pid) {
        // Range guard: dead_pid indexes std::array<..., MAX_PROCESSES> members
        // (local_slices/remote_slices/segment_counts/seg_slab_counts_). This
        // function is exposed via the unlink_process_fn callback (a C++ API
        // surface), so an out-of-range pid is UB, not an internal invariant.
        // Reject it early, matching find_process's pid<0 → return -1 contract.
        // (PR #25 P2)
        if (dead_pid < 0 || dead_pid >= static_cast<int>(MAX_PROCESSES)) {
            LOG_WARN("unlink_process_slab: dead_pid " << dead_pid
                     << " out of range [0, " << MAX_PROCESSES << ") — ignoring");
            return;
        }
        // Guard: slab may not be initialized yet (claim_rank runs during
        // init, before slab metadata is populated).
        if (!initialized_) return;
        // Acquire reclaim_lock to synchronize with check_remote_segments
        // (which writes slab metadata under reclaim_lock). Without this,
        // concurrent find_process/find_segment/free_offset could read
        // partially-cleared segment_counts/local_slices. (PR #25 P2-1)
        acquire_reclaim_lock_blocking();
        for (size_t s = 0; s < MAX_SEGMENTS; ++s) {
            small_slab_.local_slices[dead_pid][s] = {};
            small_slab_.remote_slices[dead_pid][s] = {};
            large_slab_.local_slices[dead_pid][s] = {};
            large_slab_.remote_slices[dead_pid][s] = {};
        }
        small_slab_.segment_counts[dead_pid] = 0;
        large_slab_.segment_counts[dead_pid] = 0;
        for (size_t s = 0; s < MAX_SEGMENTS; ++s) {
            small_slab_.seg_slab_counts_[dead_pid][s] = 0;
            large_slab_.seg_slab_counts_[dead_pid][s] = 0;
        }
        release_reclaim_lock();
    }

    bool is_owner() const { return backend_.is_owner_impl(); }
    bool is_initialized() const { return initialized_; }
    int rank() const { return rank_; }
    int total_processes() const { return total_processes_; }
    size_t num_cores() const { return num_cores_; }

    auto& backend() { return backend_; }
    auto& small_slab() { return small_slab_; }
    auto& large_slab() { return large_slab_; }
    auto small_shared() { return small_shared_ptrs_[rank_]; }
    auto large_shared() { return large_shared_ptrs_[rank_]; }
    auto huge_shared() { return huge_shared_ptrs_[rank_]; }
};

template<typename BackendT>
GlobalAllocator<BackendT>* GlobalAllocator<BackendT>::instance_ = nullptr;

template<typename BackendT>
std::atomic<uint16_t> GlobalAllocator<BackendT>::g_next_thread_id_{0};

// The tls_model("global-dynamic") attribute on these definitions ensures
// the LIBRARY (libuballoc.so, compiled with -fPIC) uses R_AARCH64_TLSDESC
// (General Dynamic) for thread_local access — correct for cross-module TLS.
//
// HOWEVER: executables compiled with -fPIE (the CMake default for
// POSITION_INDEPENDENT_CODE ON) emit R_AARCH64_TLS_TPREL64 (Local Exec)
// for inline functions that access these variables, even with
// -ftls-model=global-dynamic and the attribute on the class-body
// declarations. LE reads the executable's TLS block, but the variables
// are in the library's TLS block → segfault on the first access.
//
// This only manifests when a small inline function (e.g., init_thread())
// is called directly from the binary — the compiler always inlines it.
// Larger functions (init, malloc) are not inlined, so the call goes
// through the library (PLT) where GD/TLSDESC is used.
//
// Fix: consumers that call inline methods directly should define
// UBALLOC_NO_EXTERN_TEMPLATE before including uballoc.hpp. This removes
// the extern template declaration, so the binary defines its own copy
// of GlobalAllocator (including TLS vars in the executable's TLS block),
// making LE access correct.
template<typename BackendT>
__attribute__((tls_model("global-dynamic")))
thread_local uint16_t GlobalAllocator<BackendT>::tl_thread_id_ = 0;

template<typename BackendT>
__attribute__((tls_model("global-dynamic")))
thread_local Allocator<void, void>* GlobalAllocator<BackendT>::tl_allocator_ptr_ = nullptr;

template<typename BackendT>
__attribute__((tls_model("global-dynamic")))
thread_local bool GlobalAllocator<BackendT>::tl_thread_initialized_ = false;

template<typename BackendT = DistributedShmBackend<>>
inline GlobalAllocator<BackendT>& get_global_allocator() {
    return GlobalAllocator<BackendT>::get();
}

// -------------------------------------------------------------------------
// Free-function wrappers for the common case (default backend).
// Eliminates the need to call get_global_allocator() explicitly:
//
//   uballoc::init();          // after setting UBALLOC_HEAP_ID env var
//   void* p = uballoc::malloc(64);
//   uballoc::free(p);
//
// For a non-default backend, use get_global_allocator<YourBackend>().
// -------------------------------------------------------------------------

inline void init() {
    log::flush_deferred_logs();
    get_global_allocator().init();
}

inline void init_thread(uint16_t thread_id) {
    get_global_allocator().init_thread(thread_id);
}

inline void ensure_thread_init() {
    get_global_allocator().ensure_thread_init();
}

inline void* malloc(size_t size) {
    return get_global_allocator().malloc(size);
}

inline void* malloc(size_t size, uint32_t type_id) {
    return get_global_allocator().malloc(size, type_id);
}

inline void* malloc_on(size_t size, uint32_t node_index, NodeFallback fallback) {
    return get_global_allocator().malloc_on(size, node_index, fallback);
}

inline void* malloc_interleaved(size_t size, uint32_t type_id, const uint32_t* nodes,
                                size_t node_count, size_t piece_size = 0) {
    return get_global_allocator().malloc_interleaved(size, type_id, nodes, node_count, piece_size);
}

inline void* map_interleaved(uint32_t type_id) {
    return get_global_allocator().map_interleaved(type_id);
}

inline void* map_interleaved(const void* ptr) {
    return get_global_allocator().map_interleaved(ptr);
}

inline bool free_interleaved(void* ptr) {
    return get_global_allocator().free_interleaved(ptr);
}

inline uint32_t node_index_local() {
    return get_global_allocator().node_index_local();
}

inline uint32_t node_index_of(const void* ptr) {
    return get_global_allocator().node_index_of(ptr);
}

// CC: application-managed cache maintenance API. See GlobalAllocator
// members for the full contract. Writer side cleans (dc cvac + dsb sy),
// reader side clean+invalidates (dc civac + dsb sy). CC segments only — NC
// segments are rejected (safety gate). Returns true on success, false if
// rejected.
inline bool cache_writeback(void* ptr, size_t len) {
    return get_global_allocator().cache_writeback(ptr, len);
}

inline bool cache_invalidate(void* ptr, size_t len) {
    return get_global_allocator().cache_invalidate(ptr, len);
}

inline void free(void* ptr) {
    get_global_allocator().free(ptr);
}

inline void* realloc(void* ptr, size_t size) {
    return get_global_allocator().realloc(ptr, size);
}

inline void* memalign(size_t size, size_t alignment) {
    return get_global_allocator().memalign(size, alignment);
}

inline int publish(void* ptr, size_t size, uint32_t type_id) {
    return get_global_allocator().publish(ptr, size, type_id);
}

inline bool unpublish(void* ptr) {
    return get_global_allocator().unpublish(ptr);
}

inline bool unpublish_by_type(uint32_t type_id) {
    return get_global_allocator().unpublish_by_type(type_id);
}

inline bool unpublish(void* ptr, int owner_pid) {
    return get_global_allocator().unpublish(ptr, owner_pid);
}

inline PublishedInfo lookup_by_type(uint32_t type_id) {
    return get_global_allocator().lookup_by_type(type_id);
}

inline PublishedInfo lookup_by_type_blocking(uint32_t type_id, int timeout_ms = -1) {
    return get_global_allocator().lookup_by_type_blocking(type_id, timeout_ms);
}

inline PublishedInfo lookup_by_address(void* ptr) {
    return get_global_allocator().lookup_by_address(ptr);
}

inline void reset() {
    get_global_allocator().reset();
}

inline void finalize() {
    get_global_allocator().finalize();
}

inline void soft_reset() {
    get_global_allocator().soft_reset();
}

inline bool is_initialized() {
    return get_global_allocator().is_initialized();
}

inline bool is_owner() {
    return get_global_allocator().is_owner();
}

inline int rank() {
    return get_global_allocator().rank();
}

inline int total_processes() {
    return get_global_allocator().total_processes();
}

inline size_t num_cores() {
    return get_global_allocator().num_cores();
}

inline bool enable_fault_handler() {
    return get_global_allocator().enable_fault_handler();
}

inline void disable_fault_handler() {
    get_global_allocator().disable_fault_handler();
}

inline void purge() {
    get_global_allocator().purge();
}

inline ReturnStats return_stats() {
    return get_global_allocator().return_stats();
}

inline size_t usable_size(void* ptr) {
    return get_global_allocator().usable_size(ptr);
}

inline std::vector<DefragHint> defrag_hints(double threshold, size_t max_hints = SIZE_MAX) {
    return get_global_allocator().defrag_hints(threshold, max_hints);
}

inline Allocator<void, void>& current_allocator() {
    return get_global_allocator().current_allocator();
}

// -------------------------------------------------------------------------
// extern template declaration — suppress implicit instantiation of
// GlobalAllocator<DistributedShmBackend<>> in user code. The actual
// instantiation lives in libuballoc.so (src/uballoc_instances.cpp).
//
// Users who want a custom backend should #define UBALLOC_NO_EXTERN_TEMPLATE
// before including any uballoc header to remove this declaration and
// restore implicit-instantiation (header-only) behavior.
// -------------------------------------------------------------------------
#ifndef UBALLOC_NO_EXTERN_TEMPLATE
extern template class GlobalAllocator<DistributedShmBackend<>>;
#endif

}
