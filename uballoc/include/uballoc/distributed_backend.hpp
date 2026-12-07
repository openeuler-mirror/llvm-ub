// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <sys/mman.h>
#include <errno.h>
#include <cstring>
#include <string>
#include <fcntl.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdio>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <signal.h>

#include "region.hpp"
#include "log.hpp"
#include "thread.hpp"
#include "size.hpp"
#include "cache.hpp"
#include "shm_provider.hpp"
#include "fault_handler.hpp"
#ifdef UBALLOC_USE_UBSE
#include "ubshm_provider.hpp"
#endif
#include "shared_layout.hpp"
#include "uffd_handler.hpp"   // g_uffd_attached (cleanup in detach_all_regions)

namespace uballoc {

struct DistributedConfig {
    int rank;
    int total_processes;
    std::array<size_t, MAX_PROCESSES> slab_count_small;
    std::array<size_t, MAX_PROCESSES> slab_count_large;
    std::array<size_t, MAX_PROCESSES> huge_slots;
    // AR-24 (c)+(d): heap-level coherence switch. Default is set by feature-
    // bit probing (ShmProvider::share_cacheable_supported, ub_feature bit 3
    // = Share(CC)+): Sharing(CC)+ → true (CC), Sharing(CC)− → false (NC).
    // UBALLOC_COHERENCE env overrides the probe (cc/nc). Each rank resolves
    // cc_default_ independently (env + probe); config is per-rank local, not
    // shared-memory broadcast. Consistency across ranks relies on uniform
    // ub_feature (same fabric) and uniform env (deployment responsibility).
    // The setting is heap-wide uniform per AR.md AR-24 (c) ("heap-level switch
    // recommended for v1; segments are the flag carrier, avoiding shared-
    // layout upheaval"). Metadata segments follow cc_default_ too (on
    // Sharing(CC)+ fabrics a NC O_SYNC open is rejected by the device driver,
    // so metadata must be CC). The EFFECTIVE per-segment coherence is recorded
    // in SegmentDescriptor.coherence_flags so borrowers always match the real
    // backing even when a CC create degraded to NC.
    bool cc_default_ = false;
};

struct DistributedVALayout {
    std::array<uintptr_t, MAX_PROCESSES> metadata_va;

    uintptr_t data_small_start;
    std::array<size_t, MAX_PROCESSES> data_small_size;
    std::array<uintptr_t, MAX_PROCESSES> data_small_va;

    uintptr_t data_large_start;
    std::array<size_t, MAX_PROCESSES> data_large_size;
    std::array<uintptr_t, MAX_PROCESSES> data_large_va;

    uintptr_t data_huge_start;
    std::array<size_t, MAX_PROCESSES> data_huge_size;
    std::array<uintptr_t, MAX_PROCESSES> data_huge_va;

    std::array<size_t, MAX_PROCESSES + 1> cumulative_small;
    std::array<size_t, MAX_PROCESSES + 1> cumulative_large;

    size_t slabs_per_process_small;
    size_t slabs_per_process_large;
    size_t slabs_per_segment_small;
    size_t slabs_per_segment_large;

    static DistributedVALayout compute(const DistributedConfig& config,
                                        size_t min_shm_size,
                                        uintptr_t va_base) {
        DistributedVALayout layout;

        const uintptr_t metadata_base   = va_base;
        const uintptr_t data_small_base = va_base + METADATA_STRIDE;
        const uintptr_t data_large_base = va_base + METADATA_STRIDE + DATA_SMALL_STRIDE;
        const uintptr_t data_huge_base  = va_base + METADATA_STRIDE + DATA_SMALL_STRIDE + DATA_LARGE_STRIDE;

        for (int k = 0; k < config.total_processes; ++k) {
            layout.metadata_va[k] = metadata_base + k * PROCESS_STRIDE_META;
        }

        layout.slabs_per_process_small = PROCESS_STRIDE_SMALL / Small::SLAB_SIZE;
        layout.slabs_per_process_large = PROCESS_STRIDE_LARGE / Large::SLAB_SIZE;
        layout.slabs_per_segment_small = SegmentLayout<Small>::virtual_slabs_per_segment();
        layout.slabs_per_segment_large = SegmentLayout<Large>::virtual_slabs_per_segment();

        layout.cumulative_small[0] = 0;
        layout.cumulative_large[0] = 0;
        for (int k = 0; k < config.total_processes; ++k) {
            layout.cumulative_small[k + 1] = layout.cumulative_small[k] + layout.slabs_per_process_small;
            layout.cumulative_large[k + 1] = layout.cumulative_large[k] + layout.slabs_per_process_large;
        }

        layout.data_small_start = data_small_base;
        for (int k = 0; k < config.total_processes; ++k) {
            layout.data_small_va[k] = data_small_base + k * PROCESS_STRIDE_SMALL;
            if (config.slab_count_small[k] > 0) {
                auto sl = SegmentLayout<Small>::compute(config.slab_count_small[k]);
                layout.data_small_size[k] = std::max(sl.total_size, min_shm_size);
            } else {
                layout.data_small_size[k] = 0;
            }
        }

        layout.data_large_start = data_large_base;
        for (int k = 0; k < config.total_processes; ++k) {
            layout.data_large_va[k] = data_large_base + k * PROCESS_STRIDE_LARGE;
            if (config.slab_count_large[k] > 0) {
                auto sl = SegmentLayout<Large>::compute(config.slab_count_large[k]);
                layout.data_large_size[k] = std::max(sl.total_size, min_shm_size);
            } else {
                layout.data_large_size[k] = 0;
            }
        }

        layout.data_huge_start = data_huge_base;
        for (int k = 0; k < config.total_processes; ++k) {
            layout.data_huge_va[k] = data_huge_base + k * PROCESS_STRIDE_HUGE;
            if (config.huge_slots[k] > 0) {
                layout.data_huge_size[k] = std::max(
                    config.huge_slots[k] * HugeSize::SLAB_SIZE, min_shm_size);
            } else {
                layout.data_huge_size[k] = 0;
            }
        }

        layout.validate(config, min_shm_size,
                        metadata_base,
                        data_small_base, data_large_base, data_huge_base);

        return layout;
    }

    void validate(const DistributedConfig& config,
                  size_t /*min_shm_size*/,
                  uintptr_t metadata_base,
                  uintptr_t data_small_base,
                  uintptr_t data_large_base,
                  uintptr_t data_huge_base) const {
        uintptr_t metadata_end = metadata_base + config.total_processes * PROCESS_STRIDE_META;
        if (metadata_end > data_small_base) {
            LOG_ERROR("VA layout: metadata zone [0x" << std::hex << metadata_base
                      << "-0x" << metadata_end << "] overlaps data_small_base 0x"
                      << data_small_base << std::dec);
        }

        uintptr_t small_end = data_small_base + config.total_processes * PROCESS_STRIDE_SMALL;
        if (small_end > data_large_base) {
            LOG_ERROR("VA layout: data_small zone [0x" << std::hex << data_small_base
                      << "-0x" << small_end << "] overlaps data_large_base 0x"
                      << data_large_base << std::dec);
        }

        uintptr_t large_end = data_large_base + config.total_processes * PROCESS_STRIDE_LARGE;
        if (large_end > data_huge_base) {
            LOG_ERROR("VA layout: data_large zone [0x" << std::hex << data_large_base
                      << "-0x" << large_end << "] overlaps data_huge_base 0x"
                      << data_huge_base << std::dec);
        }
    }

    int find_process_small(size_t global_idx, int total_processes) const {
        if (slabs_per_process_small > 0) {
            return static_cast<int>(global_idx / slabs_per_process_small);
        }
        return find_process_binary(cumulative_small, global_idx, total_processes);
    }

    int find_process_large(size_t global_idx, int total_processes) const {
        if (slabs_per_process_large > 0) {
            return static_cast<int>(global_idx / slabs_per_process_large);
        }
        return find_process_binary(cumulative_large, global_idx, total_processes);
    }

private:
    int find_process_binary(const std::array<size_t, MAX_PROCESSES + 1>& cum,
                            size_t global_idx, int total_processes) const {
        int lo = 0, hi = total_processes - 1;
        while (lo < hi) {
            int mid = (lo + hi + 1) / 2;
            if (cum[mid] <= global_idx) lo = mid;
            else hi = mid - 1;
        }
        return lo;
    }

public:

    void print_ascii_layout(int this_pid, int total_procs) const {
        const int W = 18;

        auto fmt_size = [](size_t bytes) -> std::string {
            char buf[32];
            if (bytes >= (1ULL << 30))
                snprintf(buf, sizeof(buf), "%.1f GB", static_cast<double>(bytes) / (1ULL << 30));
            else if (bytes >= (1ULL << 20))
                snprintf(buf, sizeof(buf), "%.1f MB", static_cast<double>(bytes) / (1ULL << 20));
            else if (bytes >= (1ULL << 10))
                snprintf(buf, sizeof(buf), "%.1f KB", static_cast<double>(bytes) / (1ULL << 10));
            else
                snprintf(buf, sizeof(buf), "%zu B", bytes);
            return std::string(buf);
        };

        auto center = [&W](const std::string& s) -> std::string {
            int pad = W - static_cast<int>(s.size());
            if (pad <= 0) return s.substr(0, W);
            int left = pad / 2;
            return std::string(left, ' ') + s + std::string(pad - left, ' ');
        };

        auto fmt_va = [](uintptr_t va) -> std::string {
            char buf[32];
            snprintf(buf, sizeof(buf), "0x%012llx", static_cast<unsigned long long>(va));
            return std::string(buf);
        };

        auto sep = [&]() {
            for (int k = 0; k < total_procs; ++k) {
                std::cout << "  +" << std::string(W, '-') << "+";
                std::cout << (k + 1 < total_procs ? "   " : "\n");
            }
        };

        auto print_region = [&](const char* name,
                                const std::array<uintptr_t, MAX_PROCESSES>& vas,
                                const std::array<size_t, MAX_PROCESSES>* sizes) {
            std::cout << "\n  " << name << "\n";
            sep();
            for (int k = 0; k < total_procs; ++k) {
                std::string label = "P" + std::to_string(k) + "  " + name;
                if (k == this_pid) label += " *";
                std::cout << "  |" << center(label) << "|";
                std::cout << (k + 1 < total_procs ? "   " : "\n");
            }
            for (int k = 0; k < total_procs; ++k) {
                std::cout << "  |" << center(fmt_va(vas[k])) << "|";
                std::cout << (k + 1 < total_procs ? "   " : "\n");
            }
            if (sizes) {
                for (int k = 0; k < total_procs; ++k) {
                    std::cout << "  |" << center(fmt_size((*sizes)[k])) << "|";
                    std::cout << (k + 1 < total_procs ? "   " : "\n");
                }
            }
            sep();
        };

        std::cout << "\n"
                  << "=========================================================================\n"
                  << "               uballoc Virtual Address Space Layout\n"
                  << "                   " << total_procs
                  << " Processes  (this: P" << this_pid << ")\n"
                  << "=========================================================================\n";

        print_region("Metadata", metadata_va,   nullptr);
        print_region("Small",    data_small_va, &data_small_size);
        print_region("Large",    data_large_va, &data_large_size);
        print_region("Huge",     data_huge_va,  &data_huge_size);

        std::cout << "=========================================================================\n";
    }
};

#ifdef UBALLOC_USE_UBSE
template<typename ShmProviderT = UBShmProvider>
#else
template<typename ShmProviderT = PosixShmProvider>
#endif
class DistributedShmBackend {
public:
    using ShmProvider = ShmProviderT;
    using ShmHandle = typename ShmProviderT::ShmHandle;
    using Config = DistributedConfig;
    using VALayout = DistributedVALayout;
    using SharedRegionLayout = DistributedSharedRegionLayout;
    using AllocatorShared = DistributedAllocatorShared;
    static constexpr ShmHandle INVALID_HANDLE = ShmProviderT::INVALID_HANDLE;

    static constexpr int REGION_COUNT = 4;
    static constexpr int DATA_BRACKETS = 3;

    static size_t round_up_shm_size(size_t size) {
        size_t min_size = ShmProviderT::min_shm_size;
        if (size <= min_size) return min_size;
        return align_up(size, ShmProviderT::shm_size_granularity);
    }

    enum RegionType {
        METADATA     = 0,
        DATA_SMALL   = 1,
        DATA_LARGE   = 2,
        DATA_HUGE    = 3
    };

    struct SegmentEntry {
        Region region;
        ShmHandle handle;
        enum class State : uint8_t {
            LIVE,
            DETACHING,
            DETACHED,
            RETURNING,
            RETURNED
        };
        State state = State::LIVE;
        uint64_t detached_since_ns = 0;

        SegmentEntry() : handle(ShmProviderT::INVALID_HANDLE) {}
    };

    int rank_ = -1;
    int total_processes_ = 0;
    DistributedConfig config_;
    DistributedVALayout va_layout_;

    // VA reservation state. Set by init() before any segment mmap.
    // When va_reserved_ is true, create_and_map_own_region / attach_and_map_remote_region
    // use MAP_FIXED (overwrite our own PROT_NONE reservation) instead of MAP_FIXED_NOREPLACE.
    uintptr_t va_base_ = 0;
    bool va_reserved_ = false;
    std::string heap_id_;

    std::array<ShmHandle, MAX_PROCESSES> metadata_handles_;
    std::array<Region, MAX_PROCESSES> metadata_regions_;

    std::array<std::array<std::vector<SegmentEntry>, DATA_BRACKETS>, MAX_PROCESSES> segments_;

    std::array<bool, MAX_PROCESSES> is_owner_for_process_;

    bool initialized_ = false;
    bool own_created_ = false;
    bool all_attached_ = false;

    // Collected before detach_all_regions clears segments_/metadata.
    // Used by unlink_node_shms to delete exactly the shms that exist,
    // instead of blindly trying 48 indices per rank.
    std::vector<std::string> node_shm_names_;

    // Dynamic discovery state (Phase 1+). bootstrap_block_ is non-null only
    // when the process joined via init/bootstrap_join. The explicit
    // init path leaves these null, and attach_new_processes()
    // is a no-op (it checks bootstrap_block_ != nullptr).
    void* bootstrap_ptr_ = nullptr;
    ShmHandle bootstrap_handle_ = ShmProviderT::INVALID_HANDLE;
    BootstrapBlock* bootstrap_block_ = nullptr;
    std::mutex remote_attach_mutex_;
    std::array<uint32_t, MAX_PROCESSES> last_seen_generation_;

    // NEW (multi-proc/node): cached UBSE slot_id of the local node, set
    // in do_lazy_init via ubs_topo_node_local_get (R7: avoid calling
    // topo_node_local_get on every shm_is_unreferenced poll). For POSIX
    // (is_single_node=true), stays at 0.
    uint32_t local_node_slot_id_ = 0;
    // NEW (multi-proc/node): logical node index (0..MAX_PROCESSES-1) for
    // this process. Assigned via CAS scan-and-claim in do_lazy_init after
    // claim_rank. UINT32_MAX = unassigned (refcount code asserts this is
    // set before any refcount operation). For POSIX (is_single_node=true),
    // stays at 0 (single node = index 0).
    uint32_t my_node_index_ = 0;

    // Freed-memory-return parameters (read from env vars in init_reclaim_params).
    bool return_enabled_ = true;
    uint64_t decay1_ns_ = 5'000'000'000ULL;
    uint64_t decay2_ns_ = 60'000'000'000ULL;
    size_t reclaim_scan_small_cursor_ = 0;
    size_t reclaim_scan_large_cursor_ = 0;
    size_t total_detached_count_ = 0;
    size_t total_returned_count_ = 0;

    // Byte-level stats counters (filled into ReturnStats by return_stats())
    uint64_t requested_from_os_bytes_ = 0;
    uint64_t returned_to_os_bytes_ = 0;

    // Periodic [RECLAIM-STATS] log counter
    uint32_t scan_count_since_stats_ = 0;
    uint32_t log_stats_interval_ = 30;

    // Dead-peer heartbeat parameters (read from env in init_reclaim_params).
	// Defaults: heartbeat every 5s, declare a peer dead after 30s of silence.
    //
    //   heartbeat_enabled_       — master on/off switch (UBALLOC_HEARTBEAT_ENABLED)
    //   heartbeat_interval_ns_   — HeartbeatThread sleep interval; the shared
    //                              counter is incremented once per cycle
    //   dead_peer_timeout_ns_   — if a peer's heartbeat_seq hasn't advanced
    //                             for this long (measured by OUR local
    //                             clock), treat the peer as dead
    //   wait_unreferenced_timeout_ms_ — hard timeout for wait_for_unreferenced;
    //                             0 = no hard timeout
    //
    // Per-peer tracking (local, not shared — each reader uses its own clock):
    //   last_seen_heartbeat_seq_[k].load(std::memory_order_relaxed)  — last heartbeat_seq value observed
    //                                  from peer k
    //   last_heartbeat_change_ns_[k].load(std::memory_order_relaxed) — local time when peer k's seq last
    //                                  changed (0 = never observed)
    //
    // THREAD SAFETY: last_seen_heartbeat_seq_ and last_heartbeat_change_ns_
    // are accessed by is_peer_heartbeat_stale (called from scan_all_segments,
    // ReclaimThread) and all_peers_dead_or_silent (called from
    // wait_for_unreferenced, main thread). These do not run concurrently
    // because: (1) reset()/soft_reset() stops both ReclaimThread and
    // HeartbeatThread before wait_for_unreferenced runs; (2) scan_all_segments
    // holds reclaim_lock. If future changes allow concurrent access, a lock
    // or per-element atomics will be needed.
    bool heartbeat_enabled_ = true;
    uint64_t heartbeat_interval_ns_ = 5'000'000'000ULL;
    uint64_t dead_peer_timeout_ns_  = 30'000'000'000ULL;
    uint32_t wait_unreferenced_timeout_ms_ = 0;
    // Per-element atomics: is_peer_heartbeat_stale (scan thread) and
    // all_peers_dead_or_silent (wait path) may read/write the same
    // element concurrently. Using atomics avoids data race UB.
    std::array<std::atomic<uint64_t>, MAX_PROCESSES> last_seen_heartbeat_seq_{};
    std::array<std::atomic<uint64_t>, MAX_PROCESSES> last_heartbeat_change_ns_{};

    void init_reclaim_params() {
        const char* enabled = std::getenv("UBALLOC_RECLAIM_ENABLED");
        if (enabled) return_enabled_ = (std::atoi(enabled) != 0);

        const char* d1 = std::getenv("UBALLOC_RECLAIM_DECAY1_MS");
        if (d1) {
            int ms = std::atoi(d1);
            if (ms >= 0) decay1_ns_ = static_cast<uint64_t>(ms) * 1'000'000ULL;
        }

        const char* d2 = std::getenv("UBALLOC_RECLAIM_DECAY2_MS");
        if (d2) {
            int ms = std::atoi(d2);
            if (ms >= 0) decay2_ns_ = static_cast<uint64_t>(ms) * 1'000'000ULL;
        }

        const char* se = std::getenv("UBALLOC_RECLAIM_STATS");
        if (se) {
            uballoc::reclaim_stats_enabled().store(
                std::atoi(se) != 0, std::memory_order_relaxed);
        }

        const char* lsi = std::getenv("UBALLOC_RECLAIM_LOG_STATS_INTERVAL");
        if (lsi) {
            int v = std::atoi(lsi);
            if (v > 0) log_stats_interval_ = static_cast<uint32_t>(v);
        }

        const char* hbe = std::getenv("UBALLOC_HEARTBEAT_ENABLED");
        if (hbe) {
            heartbeat_enabled_ = (std::atoi(hbe) != 0);
        }
        const char* hbi = std::getenv("UBALLOC_HEARTBEAT_INTERVAL_MS");
        if (hbi) {
            int ms = std::atoi(hbi);
            if (ms > 0) {
                heartbeat_interval_ns_ = static_cast<uint64_t>(ms) * 1'000'000ULL;
            } else {
                LOG_WARN("UBALLOC_HEARTBEAT_INTERVAL_MS must be a positive integer"
                         << " (got " << ms << "), ignoring");
            }
        }
        const char* dpt = std::getenv("UBALLOC_DEAD_PEER_TIMEOUT_MS");
        if (dpt) {
            int ms = std::atoi(dpt);
            if (ms > 0) {
                dead_peer_timeout_ns_ = static_cast<uint64_t>(ms) * 1'000'000ULL;
            } else {
                LOG_WARN("UBALLOC_DEAD_PEER_TIMEOUT_MS must be a positive integer"
                         << " (got " << ms << "), ignoring");
            }
        }
        // Dead_peer_timeout must be > heartbeat_interval, otherwise a live
		// peer's heartbeat gap always exceeds the timeout and the peer is
		// periodically misdetected as dead → force-detach of its LIVE borrowed
		// segments (SIGSEGV) + premature unlink (SIGBUS).
        // Auto-adjust to 2× interval with a warning rather than aborting
        // init — aborting leaves partial state (own regions created, etc.)
        // that causes crashes in destructors.
        if (heartbeat_enabled_ && dead_peer_timeout_ns_ <= heartbeat_interval_ns_) {
            LOG_WARN("UBALLOC_DEAD_PEER_TIMEOUT_MS (" << (dead_peer_timeout_ns_ / 1000000)
                     << "ms) must be > UBALLOC_HEARTBEAT_INTERVAL_MS ("
                     << (heartbeat_interval_ns_ / 1000000)
                     << "ms) — auto-adjusting timeout to 2× interval ("
                     << (heartbeat_interval_ns_ * 2 / 1000000) << "ms)");
            dead_peer_timeout_ns_ = heartbeat_interval_ns_ * 2;
        }
        const char* wut = std::getenv("UBALLOC_WAIT_UNREFERENCED_TIMEOUT_MS");
        if (wut) {
            int ms = std::atoi(wut);
            if (ms >= 0) wait_unreferenced_timeout_ms_ = static_cast<uint32_t>(ms);
        }

        LOG_INFO("init_reclaim_params: enabled=" << return_enabled_
                 << " decay1_ns=" << decay1_ns_
                 << " decay2_ns=" << decay2_ns_
                 << " stats=" << uballoc::reclaim_stats_enabled().load()
                 << " log_stats_interval=" << log_stats_interval_
                 << " heartbeat_enabled=" << heartbeat_enabled_
                 << " heartbeat_interval_ns=" << heartbeat_interval_ns_
                 << " dead_peer_timeout_ns=" << dead_peer_timeout_ns_
                 << " wait_unreferenced_timeout_ms=" << wait_unreferenced_timeout_ms_);
    }

    static uint64_t steady_now_ns() {
        auto tp = std::chrono::steady_clock::now().time_since_epoch();
        return static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(tp).count());
    }

    // Write this process's heartbeat — increment the shared counter in our
	// bootstrap slot. Called by HeartbeatThread (every heartbeat_interval_ns_)
	// and once from init() for immediate visibility.
    //
    // Writes a monotonic COUNTER (not a timestamp) — see the comment on
    // BootstrapSlot::heartbeat_seq for why cross-node timestamp comparison
    // is incorrect. Readers detect staleness by observing the counter stop
    // advancing, measured with the READER's own local clock. This makes
    // the mechanism correct across nodes with different CLOCK_MONOTONIC
    // epochs.
    void write_heartbeat() {
        if (!bootstrap_block_ || rank_ < 0) return;
        if (!heartbeat_enabled_) return;
        bootstrap_block_->slots[rank_].heartbeat_seq
            .fetch_add(1, std::memory_order_release);
#ifdef __aarch64__
        if (cc_mode_enabled().load(std::memory_order_relaxed)) {
            void* seq_addr = &bootstrap_block_->slots[rank_].heartbeat_seq;
            asm volatile("dc cvac, %0" : : "r"(seq_addr) : "memory");
            asm volatile("dsb sy" ::: "memory");
        }
#endif
    }

    // Return true if peer_rank's heartbeat is stale.
    //
    // Uses a counter-based approach: the reader tracks the last-seen
    // counter value for each peer and the local time when it last
    // changed. If the counter hasn't advanced within dead_peer_timeout_ns
    // (measured by the READER's own clock), the peer is declared dead.
    //
    // This is correct across nodes because it never compares timestamps
    // across machines — it only checks "has the counter stopped
    // advancing?" using the reader's local clock to measure elapsed time.
    //
    // A peer that has claimed a slot but never written a heartbeat
    // (seq==0) is NOT considered stale — it may have just joined. The
    // existing kill(pid,0) join-time path (claim_rank) handles dead
    // processes that never wrote a heartbeat.
    bool is_peer_heartbeat_stale(int peer_rank, uint64_t now_ns) {
        if (!bootstrap_block_ || peer_rank < 0 ||
            peer_rank >= static_cast<int>(MAX_PROCESSES)) return false;
#ifdef __aarch64__
        if (cc_mode_enabled().load(std::memory_order_relaxed)) {
            void* pid_addr = &bootstrap_block_->slots[peer_rank].pid;
            void* seq_addr = &bootstrap_block_->slots[peer_rank].heartbeat_seq;
            asm volatile("dc civac, %0" : : "r"(pid_addr) : "memory");
            asm volatile("dc civac, %0" : : "r"(seq_addr) : "memory");
        }
            asm volatile("dsb sy" ::: "memory");
#endif
        int32_t pid = bootstrap_block_->slots[peer_rank].pid.load(
            std::memory_order_acquire);
        if (pid == 0) return false;  // slot empty — no peer there
        uint64_t seq = bootstrap_block_->slots[peer_rank].heartbeat_seq.load(
            std::memory_order_acquire);
        if (seq == 0) return false;  // peer hasn't written yet — give grace

        if (seq != last_seen_heartbeat_seq_[peer_rank].load(std::memory_order_relaxed)) {
            // Counter advanced — peer is alive. Record the new value and
            // the local time we observed the change.
            last_seen_heartbeat_seq_[peer_rank].store(seq, std::memory_order_relaxed);
            last_heartbeat_change_ns_[peer_rank].store(now_ns, std::memory_order_relaxed);
            return false;
        }
        // Counter unchanged since last observation. Check how long it
        // has been stagnant (using OUR local clock — no cross-node
        // timestamp comparison).
        uint64_t last_change = last_heartbeat_change_ns_[peer_rank].load(std::memory_order_relaxed);
        if (last_change == 0) {
            // First observation of this peer (seq != 0 but we never
            // recorded it). Record now; don't declare stale yet.
            last_seen_heartbeat_seq_[peer_rank].store(seq, std::memory_order_relaxed);
            last_heartbeat_change_ns_[peer_rank].store(now_ns, std::memory_order_relaxed);
            return false;
        }
        return (now_ns - last_change) > dead_peer_timeout_ns_;
    }

    DistributedShmBackend() {
        for (size_t i = 0; i < MAX_PROCESSES; ++i) {
            metadata_handles_[i] = ShmProviderT::INVALID_HANDLE;
            last_seen_generation_[i] = 0;
        }
    }

    void* metadata_address(int pid) const {
        return metadata_regions_[pid].address;
    }

    void* data_address(int pid, int bracket, size_t seg = 0) const {
        if (seg < segments_[pid][bracket].size())
            return segments_[pid][bracket][seg].region.address;
        return nullptr;
    }

    SegmentDirectory* segment_directory(int pid, int bracket) {
        char* meta = static_cast<char*>(metadata_regions_[pid].address);
        if (!meta) return nullptr;
        DistributedSharedRegionLayout sl = compute_distributed_shared_region_layout<DistributedAllocatorShared>(
            pid, total_processes_, config_.huge_slots[pid],
            config_.slab_count_small[pid], config_.slab_count_large[pid]);
        size_t offsets[] = {sl.seg_dir_small_offset, sl.seg_dir_large_offset, sl.seg_dir_huge_offset};
        return reinterpret_cast<SegmentDirectory*>(meta + offsets[bracket]);
    }

    // AR-24: read a remote segment's recorded coherence contract from its
    // descriptor. Returns true if the lender created this segment cacheable
    // (CC), false for NC. Safe to call before attaching the segment itself —
    // the descriptor lives in the METADATA region, which is always attached
    // first. Used by attach_all_remote_regions and attach_data_segment to
    // match the lender's O_SYNC-vs-plain-open contract.
    bool segment_is_cc(int pid, int bracket, int seg_idx) {
        SegmentDirectory* dir = segment_directory(pid, bracket);
        if (!dir) return false;
        if (static_cast<size_t>(seg_idx) >= MAX_SEGMENTS) return false;
#ifdef __aarch64__
        if (cc_mode_enabled().load(std::memory_order_relaxed)) {
            char* desc = reinterpret_cast<char*>(&dir->descs[seg_idx]);
            for (size_t off = 0; off < sizeof(SegmentDescriptor); off += 64) {
                asm volatile("dc civac, %0" : : "r"(desc + off) : "memory");
            }
        }
            asm volatile("dsb sy" ::: "memory");
#endif
        uint32_t ready = dir->descs[seg_idx].ready.load(std::memory_order_acquire);
        if (ready != 1u) return false;
        // CRC guards coherence_flags (it is in the CRC span), so a ready+valid
        // descriptor's coherence_flags is trustworthy.
        if (dir->descs[seg_idx].crc32 != dir->descs[seg_idx].compute_checksum()) return false;
        return dir->descs[seg_idx].coherence_flags == SegmentDescriptor::COHERENCE_CC;
    }

    std::atomic<uint64_t>* huge_slots_ptr(int pid) {
        char* meta = static_cast<char*>(metadata_regions_[pid].address);
        if (!meta) return nullptr;
        DistributedSharedRegionLayout sl = compute_distributed_shared_region_layout<DistributedAllocatorShared>(
            pid, total_processes_, config_.huge_slots[pid],
            config_.slab_count_small[pid], config_.slab_count_large[pid]);
        return reinterpret_cast<std::atomic<uint64_t>*>(meta + sl.huge_slots_offset);
    }

    bool is_owner_impl() const {
        return is_owner_for_process_[rank_];
    }

    void mark_not_owner_impl() {
        is_owner_for_process_[rank_] = false;
    }

    bool is_owner_for_process(int pid) const {
        return is_owner_for_process_[pid];
    }

    uintptr_t segment_va(int pid, int bracket, int seg_idx) const {
        uintptr_t base_vas[] = {
            va_layout_.data_small_va[pid],
            va_layout_.data_large_va[pid],
            va_layout_.data_huge_va[pid]
        };
        return base_vas[bracket] + static_cast<uintptr_t>(seg_idx) * SEGMENT_VA_SIZE;
    }

    // -----------------------------------------------------------------------
    // Bootstrap shm: P0 publishes chosen va_base; other processes read it.
    // The bootstrap shm is small (one page), name-based, and mapped at a
    // kernel-chosen address (no fixed VA required).
    // -----------------------------------------------------------------------
    // §9d: publish_va_base_to_bootstrap and read_va_base_from_bootstrap
    // were REMOVED (dead code — superseded by bootstrap_join, which handles
    // both P0 create and non-P0 attach paths with proper P0 zero-init of
    // all new BootstrapBlock fields). cleanup_bootstrap was also REMOVED
    // (R5: don't shm_delete the bootstrap shm in the destructor — let the
    // cleanup script handle it; the lender's self-map keeps import_desc_cnt
    // > 0 forever, so shm_delete never completes, and force-deleting would
    // SIGBUS other procs on the lender's node still mapping the bootstrap).

    void release_reservation() {
        if (va_reserved_ && va_base_ != 0) {
            release_va_reservation(va_base_);
            va_reserved_ = false;
            LOG_INFO("release_va_reservation: base=0x" << std::hex << va_base_ << std::dec);
        }
    }

    // -----------------------------------------------------------------------
    // Dynamic discovery: bootstrap join, rank claiming, lazy attach, stale
    // slot reclamation. These are only used by the init() path.
    // The explicit init() path does not call these.
    // -----------------------------------------------------------------------

    struct BootstrapJoinResult {
        uintptr_t va_base;
        bool reserved;
        bool is_p0;
    };

    Result<BootstrapJoinResult> bootstrap_join(const std::string& heap_id) {
        std::string name = ShmProviderT::bootstrap_shm_name(heap_id);
        const size_t effective_size = round_up_shm_size(BOOTSTRAP_SIZE);

        // AR-24 (c)+(d): determine CC mode for bootstrap shm. bootstrap_join
        // runs before config_ is set, so replicate the same logic as
        // GlobalAllocator::init: UBALLOC_COHERENCE env overrides; otherwise
        // probe ub_feature Share(CC)+ for the default.
        bool cc = false;
        const char* coh_env = std::getenv("UBALLOC_COHERENCE");
        if (coh_env && *coh_env) {
            std::string coh(coh_env);
            if (coh == "cc") cc = true;
            else if (coh == "nc" || coh == "NC") cc = false;
            else cc = ShmProviderT::share_cacheable_supported();  // unrecognized
        } else {
            cc = ShmProviderT::share_cacheable_supported();
        }

        bool is_p0 = false;
        ShmHandle handle = ShmProviderT::INVALID_HANDLE;

        auto create_res = ShmProviderT::shm_try_create_on(name, effective_size, 0, cc);
        if (is_ok(create_res)) {
            handle = unwrap(create_res);
            is_p0 = true;
        } else {
            Error& err = unwrap_err(create_res);
            if (err.kind != ErrorKind::ShmExists) {
                return err;
            }
            auto attach_res = ShmProviderT::shm_attach(name, cc);
            if (is_err(attach_res)) {
                return unwrap_err(attach_res);
            }
            handle = unwrap(attach_res);
            is_p0 = false;
        }

        void* p = ::mmap(nullptr, effective_size, PROT_READ | PROT_WRITE,
                         MAP_SHARED, ShmProviderT::shm_handle_fd(handle), 0);
        if (p == MAP_FAILED) {
            ShmProviderT::shm_close(handle);
            if (is_p0) ShmProviderT::shm_unlink(name);
            return Error(ErrorKind::Mmap, std::error_code(errno, std::system_category()));
        }

        bootstrap_ptr_ = p;
        bootstrap_handle_ = handle;
        bootstrap_block_ = static_cast<BootstrapBlock*>(p);

        uintptr_t va_base = 0;
        bool reserved = false;

        if (is_p0) {
            if (g_early_va.attempted && g_early_va.reserved) {
                va_base = g_early_va.base;
                reserved = true;
                g_va_reservation_active = true;
                g_va_reservation_base = va_base;
                LOG_INFO("bootstrap_join: adopted early VA reservation at 0x"
                         << std::hex << va_base << std::dec);
            } else {
                va_base = probe_and_reserve_va();
                reserved = (va_base != 0);
                if (va_base == 0) {
                    LOG_WARN("bootstrap_join: all VA candidates exhausted, per-segment fallback");
                    va_base = DEFAULT_VA_BASE;
                }
            }
            bootstrap_block_->va_base.store(va_base, std::memory_order_relaxed);
            bootstrap_block_->reserved.store(reserved ? 1u : 0u, std::memory_order_relaxed);
            for (size_t i = 0; i < MAX_PROCESSES; ++i) {
                bootstrap_block_->slots[i].pid.store(0, std::memory_order_relaxed);
                bootstrap_block_->slots[i].generation.store(0, std::memory_order_relaxed);
                bootstrap_block_->slots[i].ready.store(0, std::memory_order_relaxed);
                bootstrap_block_->slots[i].node_slot_id.store(0, std::memory_order_relaxed);
                bootstrap_block_->slots[i].node_index.store(UINT32_MAX, std::memory_order_relaxed);
                bootstrap_block_->metadata_sizes[i].store(0, std::memory_order_relaxed);
                bootstrap_block_->node_proc_count[i].store(0, std::memory_order_relaxed);
                bootstrap_block_->bootstrap_refcount[i].store(0, std::memory_order_relaxed);
                for (size_t j = 0; j < MAX_PROCESSES; ++j) {
                    bootstrap_block_->metadata_refcount[i][j].store(0, std::memory_order_relaxed);
                }
            }
            bootstrap_block_->magic.store(BOOTSTRAP_MAGIC, std::memory_order_release);
            bootstrap_block_->ready.store(1, std::memory_order_release);
            ::msync(p, effective_size, MS_SYNC);

            LOG_INFO("bootstrap_join: created bootstrap as P0, va_base=0x"
                     << std::hex << va_base << " reserved=" << reserved << std::dec);
        } else {
            int elapsed = 0;
            constexpr int timeout_ms = 30000;
            while (bootstrap_block_->ready.load(std::memory_order_acquire) != 1 ||
                   bootstrap_block_->magic.load(std::memory_order_relaxed) != BOOTSTRAP_MAGIC) {
                ::usleep(1000);
                elapsed++;
                if (elapsed >= timeout_ms) {
                    size_t bs_size = round_up_shm_size(BOOTSTRAP_SIZE);
                    ::munmap(p, bs_size);
                    ShmProviderT::shm_close(handle);
                    bootstrap_ptr_ = nullptr;
                    bootstrap_block_ = nullptr;
                    bootstrap_handle_ = ShmProviderT::INVALID_HANDLE;
                    return Error(ErrorKind::Shm, "bootstrap timeout waiting for P0");
                }
            }
            va_base = bootstrap_block_->va_base.load(std::memory_order_relaxed);
            reserved = bootstrap_block_->reserved.load(std::memory_order_relaxed) != 0;

            LOG_INFO("bootstrap_join: attached to bootstrap as non-P0, va_base=0x"
                     << std::hex << va_base << std::dec);
        }

        return BootstrapJoinResult{va_base, reserved, is_p0};
    }

    int claim_rank() {
        int32_t my_pid = static_cast<int32_t>(::getpid());
        for (int i = 0; i < static_cast<int>(MAX_PROCESSES); ++i) {
#ifdef __aarch64__
            if (cc_mode_enabled().load(std::memory_order_relaxed)) {
                void* pid_addr = &bootstrap_block_->slots[i].pid;
                asm volatile("dc civac, %0" : : "r"(pid_addr) : "memory");
            }
            asm volatile("dsb sy" ::: "memory");
#endif
            int32_t pid_in_slot = bootstrap_block_->slots[i].pid.load(std::memory_order_acquire);

            int32_t expected = 0;
            if (pid_in_slot == 0) {
                if (bootstrap_block_->slots[i].pid.compare_exchange_strong(
                        expected, my_pid,
                        std::memory_order_acq_rel, std::memory_order_acquire)) {
                    uint32_t gen = bootstrap_block_->slots[i].generation.load(std::memory_order_relaxed);
                    bootstrap_block_->slots[i].generation.store(gen + 1, std::memory_order_release);
                    bootstrap_block_->slots[i].ready.store(0, std::memory_order_relaxed);
                    last_seen_generation_[i] = gen + 1;
#ifdef __aarch64__
                    if (cc_mode_enabled().load(std::memory_order_relaxed)) {
                        void* pid_addr = &bootstrap_block_->slots[i].pid;
                        void* gen_addr = &bootstrap_block_->slots[i].generation;
                        void* ready_addr = &bootstrap_block_->slots[i].ready;
                        asm volatile("dc cvac, %0" : : "r"(pid_addr) : "memory");
                        asm volatile("dc cvac, %0" : : "r"(gen_addr) : "memory");
                        asm volatile("dc cvac, %0" : : "r"(ready_addr) : "memory");
                        asm volatile("dsb sy" ::: "memory");
                    }
#endif
                    LOG_INFO("claim_rank: claimed slot " << i << " pid=" << my_pid << " gen=" << (gen + 1));
                    return i;
                }
                continue;
            }

            // Dead-slot detection (step 7). For POSIX (is_single_node),
            // all processes are same-node → kill(pid, 0) is reliable.
            // For UBSE, kill(pid, 0) returns ESRCH for ALL cross-node
            // processes (alive or dead), so we use ubs_mem_shm_get to
            // check the rank's metadata shm stage instead.
            uint32_t slot_node = bootstrap_block_->slots[i].node_slot_id
                .load(std::memory_order_acquire);

            bool is_dead = false;
            if (slot_node == local_node_slot_id_ || slot_node == 0) {
                // Same node, or slot_node unset (process may have died
                // before completing assign_node_index). kill(pid, 0) is
                // reliable for same-node processes. For slot_node==0 on
                // UBSE, this is a fallback — it works for same-node dead
                // processes, and for cross-node it returns ESRCH (which
                // we double-check below via ubs_mem_shm_get).
                is_dead = (pid_in_slot != my_pid &&
                           ::kill(pid_in_slot, 0) == -1 && errno == ESRCH);
            }

            if (!is_dead && slot_node != local_node_slot_id_ && slot_node != 0) {
                // Different node (UBSE only). This branch references
                // ShmProviderT::is_rank_dead_cross_node, a dependent name
                // that is only instantiated for UBSE (is_single_node=false).
                // For POSIX, this branch is discarded at compile time.
                if constexpr (!ShmProviderT::is_single_node) {
                    is_dead = ShmProviderT::is_rank_dead_cross_node(heap_id_, i);
                }
            }

            if (!is_dead && slot_node == 0 && pid_in_slot != my_pid) {
                // slot_node==0 and kill returned ESRCH. For UBSE, this
                // could be a cross-node alive process (kill always returns
                // ESRCH cross-node). Double-check with ubs_mem_shm_get.
                if constexpr (!ShmProviderT::is_single_node) {
                    is_dead = ShmProviderT::is_rank_dead_cross_node(heap_id_, i);
                }
            }

            if (is_dead) {
                // R3: Fix stale counters before reclaiming the slot.
                // Decrement node_proc_count for the dead rank's node.
                uint32_t stale_node_idx = bootstrap_block_->slots[i].node_index
                    .load(std::memory_order_acquire);
                if (stale_node_idx < MAX_PROCESSES) {
                    bootstrap_block_->node_proc_count[stale_node_idx]
                        .fetch_sub(1, std::memory_order_acq_rel);
                }
                // Reset metadata_refcount for this rank (the dead process
                // may have left stale refcounts).
                for (int j = 0; j < static_cast<int>(MAX_PROCESSES); ++j) {
                    bootstrap_block_->metadata_refcount[i][j]
                        .store(0, std::memory_order_relaxed);
                }

                LOG_INFO("claim_rank: slot " << i << " pid=" << pid_in_slot
                         << " node_slot=" << slot_node << " is dead, reclaiming");

                unlink_process_shms(i);

                expected = pid_in_slot;
                if (bootstrap_block_->slots[i].pid.compare_exchange_strong(
                        expected, my_pid,
                        std::memory_order_acq_rel, std::memory_order_acquire)) {
                    uint32_t gen = bootstrap_block_->slots[i].generation.load(std::memory_order_relaxed);
                    bootstrap_block_->slots[i].generation.store(gen + 1, std::memory_order_release);
                    bootstrap_block_->slots[i].ready.store(0, std::memory_order_relaxed);
                    bootstrap_block_->slots[i].node_slot_id.store(0, std::memory_order_relaxed);
                    bootstrap_block_->slots[i].node_index.store(UINT32_MAX, std::memory_order_relaxed);
                    // Clear the dead process's stale heartbeat so peers don't
					// immediately mis-detect us as dead based on its timestamp.
					// Our first write_heartbeat() will publish a fresh value.
                    bootstrap_block_->slots[i].heartbeat_seq.store(0, std::memory_order_relaxed);
                    last_seen_generation_[i] = gen + 1;
                    LOG_INFO("claim_rank: reclaimed slot " << i << " pid=" << my_pid << " gen=" << (gen + 1));
                    return i;
                }
            }
        }
        LOG_WARN("claim_rank: no empty or stale slot found");
        return -1;
    }

    // §1: Assign node_index (steps 7-8). Called from do_lazy_init AFTER
    // claim_rank, BEFORE incrementing node_proc_count/bootstrap_refcount.
    // Uses CAS to avoid two processes on the same node claiming different
    // node_index values. For POSIX (is_single_node=true), node_index stays
    // at 0 (no-op). local_node_slot_id_ is already cached in do_lazy_init
    // before this method is called.
    void assign_node_index() {
        if constexpr (ShmProviderT::is_single_node) {
            my_node_index_ = 0;
            return;
        }

        // local_node_slot_id_ is already set in do_lazy_init (from
        // ShmProvider::get_local_node_slot_id()). Publish it to our slot.
        bootstrap_block_->slots[rank_].node_slot_id.store(
            local_node_slot_id_, std::memory_order_release);

        // Step 1: Scan for an existing slot on my node (reuse its node_index)
        uint32_t my_node_index = UINT32_MAX;
        for (int k = 0; k < static_cast<int>(MAX_PROCESSES); ++k) {
            if (k == rank_) continue;
            uint32_t sid = bootstrap_block_->slots[k].node_slot_id
                .load(std::memory_order_acquire);
            if (sid == local_node_slot_id_ && sid != 0) {
                uint32_t idx = bootstrap_block_->slots[k].node_index
                    .load(std::memory_order_acquire);
                if (idx != UINT32_MAX) {
                    my_node_index = idx;
                    break;
                }
            }
        }

        // Step 2: If not found, scan for the lowest unused node_index
        if (my_node_index == UINT32_MAX) {
            bool used[MAX_PROCESSES] = {};
            for (int k = 0; k < static_cast<int>(MAX_PROCESSES); ++k) {
                uint32_t idx = bootstrap_block_->slots[k].node_index
                    .load(std::memory_order_acquire);
                if (idx < MAX_PROCESSES) used[idx] = true;
            }
            for (uint32_t i = 0; i < MAX_PROCESSES; ++i) {
                if (!used[i]) {
                    my_node_index = i;
                    break;
                }
            }
        }

        // Step 3: CAS — only the first writer wins; losers adopt the winner
        uint32_t expected = UINT32_MAX;
        if (!bootstrap_block_->slots[rank_].node_index
                .compare_exchange_strong(expected, my_node_index,
                                          std::memory_order_acq_rel,
                                          std::memory_order_acquire)) {
            my_node_index = expected;  // adopt the winner's value
        }

        // Step 4: Write-then-verify — re-scan for conflicting node_index
        // on same node. Another process on my node may have won the race
        // with a different index (e.g., step 2 picked different lowest-
        // unused values due to interleaving). Adopt the existing value.
        for (int k = 0; k < static_cast<int>(MAX_PROCESSES); ++k) {
            if (k == rank_) continue;
            uint32_t sid = bootstrap_block_->slots[k].node_slot_id
                .load(std::memory_order_acquire);
            uint32_t idx = bootstrap_block_->slots[k].node_index
                .load(std::memory_order_acquire);
            if (sid == local_node_slot_id_ && sid != 0 &&
                idx != UINT32_MAX && idx != my_node_index) {
                my_node_index = idx;
                bootstrap_block_->slots[rank_].node_index
                    .store(my_node_index, std::memory_order_release);
                break;
            }
        }

        my_node_index_ = my_node_index;
        LOG_INFO("assign_node_index: rank=" << rank_
                 << " node_slot_id=" << local_node_slot_id_
                 << " node_index=" << my_node_index_);
    }

    int reclaim_dead_slot() {
        int32_t my_pid = static_cast<int32_t>(::getpid());
        for (int i = 0; i < static_cast<int>(MAX_PROCESSES); ++i) {
#ifdef __aarch64__
            if (cc_mode_enabled().load(std::memory_order_relaxed)) {
                void* pid_addr = &bootstrap_block_->slots[i].pid;
                asm volatile("dc civac, %0" : : "r"(pid_addr) : "memory");
            }
            asm volatile("dsb sy" ::: "memory");
#endif
            int32_t pid_in_slot = bootstrap_block_->slots[i].pid.load(std::memory_order_acquire);
            if (pid_in_slot == 0 || pid_in_slot == my_pid) continue;

            if (::kill(pid_in_slot, 0) == 0 || errno != ESRCH) continue;

            LOG_INFO("reclaim_dead_slot: slot " << i << " pid=" << pid_in_slot << " is dead, reclaiming");
            unlink_process_shms(i);

            int32_t expected = pid_in_slot;
            if (bootstrap_block_->slots[i].pid.compare_exchange_strong(
                    expected, my_pid,
                    std::memory_order_acq_rel, std::memory_order_acquire)) {
                uint32_t gen = bootstrap_block_->slots[i].generation.load(std::memory_order_relaxed);
                bootstrap_block_->slots[i].generation.store(gen + 1, std::memory_order_release);
                bootstrap_block_->slots[i].ready.store(0, std::memory_order_relaxed);
                last_seen_generation_[i] = gen + 1;
                LOG_INFO("reclaim_dead_slot: claimed slot " << i << " gen=" << (gen + 1));
                return i;
            }
        }
        return -1;
    }

    void set_slot_ready(int rank, uint64_t metadata_size = 0) {
        if (bootstrap_block_ && rank >= 0) {
            if (metadata_size > 0) {
                bootstrap_block_->metadata_sizes[rank].store(
                    metadata_size, std::memory_order_release);
#ifdef __aarch64__
                if (cc_mode_enabled().load(std::memory_order_relaxed)) {
                    void* addr = &bootstrap_block_->metadata_sizes[rank];
                    asm volatile("dc cvac, %0" : : "r"(addr) : "memory");
                }
#endif
            }
            bootstrap_block_->slots[rank].ready.store(1, std::memory_order_release);
#ifdef __aarch64__
            if (cc_mode_enabled().load(std::memory_order_relaxed)) {
                void* ready_addr = &bootstrap_block_->slots[rank].ready;
                asm volatile("dc cvac, %0" : : "r"(ready_addr) : "memory");
                asm volatile("dsb sy" ::: "memory");
            }
#endif
            if (bootstrap_ptr_) {
                size_t bs_size = round_up_shm_size(BOOTSTRAP_SIZE);
                ::msync(bootstrap_ptr_, bs_size, MS_SYNC);
            }
        }
    }

    bool wait_for_slot_ready(int rank, int timeout_ms = 30000) {
        if (!bootstrap_block_ || rank < 0) return false;
        int elapsed = 0;
        while (bootstrap_block_->slots[rank].ready.load(std::memory_order_acquire) != 1) {
            ::usleep(1000);
            elapsed++;
            if (elapsed >= timeout_ms) return false;
        }
        return true;
    }

    void attach_new_processes() {
        if (!bootstrap_block_) return;

        std::lock_guard<std::mutex> lock(remote_attach_mutex_);

        for (int k = 0; k < static_cast<int>(MAX_PROCESSES); ++k) {
            if (k == rank_) continue;

#ifdef __aarch64__
            if (cc_mode_enabled().load(std::memory_order_relaxed)) {
                void* pid_addr = &bootstrap_block_->slots[k].pid;
                void* ready_addr = &bootstrap_block_->slots[k].ready;
                asm volatile("dc civac, %0" : : "r"(pid_addr) : "memory");
                asm volatile("dc civac, %0" : : "r"(ready_addr) : "memory");
            }
            asm volatile("dsb sy" ::: "memory");
#endif
            int32_t pid_in_slot = bootstrap_block_->slots[k].pid.load(std::memory_order_acquire);
            if (pid_in_slot == 0) {
                // Slot cleared — process exited. Release our borrows on
                // its METADATA only (not data segments) so the exiting
                // process's wait_for_unreferenced() can progress.
                //
                // Data segment borrows are NOT released here because:
                //   - The local allocator may still reference the remote
                //     slabs (from cross-process free → attach → sized queue)
                //   - Munmapping data segments would cause SIGSEGV when
                //     the allocator accesses the slab data
                //   - Data segment borrows are released when the local
                //     process exits (detach_all_regions) or when UBSE
                //     auto-cleans on crash
                if (metadata_regions_[k].address != nullptr) {
                    LOG_INFO("attach_new_processes: P" << k
                             << " slot cleared (pid=0), releasing metadata borrow");
                    if (metadata_regions_[k].address && metadata_regions_[k].size > 0) {
                        ::munmap(metadata_regions_[k].address, metadata_regions_[k].size);
                        metadata_regions_[k] = Region{};
                    }
                    if (metadata_handles_[k] != ShmProviderT::INVALID_HANDLE) {
                        detach_with_refcount(k, METADATA, 0, metadata_handles_[k]);
                        metadata_handles_[k] = ShmProviderT::INVALID_HANDLE;
                    }
                    is_owner_for_process_[k] = false;
                }
                continue;
            }
            uint32_t slot_ready = bootstrap_block_->slots[k].ready.load(std::memory_order_acquire);
            if (slot_ready != 1) continue;

            uint32_t current_gen = bootstrap_block_->slots[k].generation.load(std::memory_order_acquire);

            if (metadata_regions_[k].address != nullptr) {
                if (current_gen == last_seen_generation_[k]) {
                    continue;
                }
                LOG_INFO("attach_new_processes: generation changed for P" << k
                         << " (" << last_seen_generation_[k] << " -> " << current_gen << "), re-attaching");
                if (metadata_regions_[k].address && metadata_regions_[k].size > 0) {
                    ::munmap(metadata_regions_[k].address, metadata_regions_[k].size);
                    metadata_regions_[k] = Region{};
                }
                if (metadata_handles_[k] != ShmProviderT::INVALID_HANDLE) {
                    // Use detach_with_refcount (NOT shm_close) to
                    // properly decrement the refcount that was
                    // incremented by the original attach_with_refcount.
                    // shm_close detaches without decrementing, causing
                    // a refcount leak → double-increment on re-attach.
                    detach_with_refcount(k, METADATA, 0, metadata_handles_[k]);
                    metadata_handles_[k] = ShmProviderT::INVALID_HANDLE;
                }
                for (int b = 0; b < DATA_BRACKETS; ++b) {
                    int seg_idx = 0;
                    for (auto& seg : segments_[k][b]) {
                        if (seg.region.address && seg.region.size > 0) {
                            ::munmap(seg.region.address, seg.region.size);
                        }
                        if (seg.handle != ShmProviderT::INVALID_HANDLE) {
                            detach_with_refcount(k, static_cast<RegionType>(b + 1),
                                                 seg_idx, seg.handle);
                        }
                        ++seg_idx;
                    }
                    segments_[k][b].clear();
                }
                is_owner_for_process_[k] = false;
            }

            typename DistributedShmBackend<ShmProviderT>::SharedRegionLayout remote_sl =
                compute_distributed_shared_region_layout<DistributedAllocatorShared>(
                    k, MAX_PROCESSES, config_.huge_slots[k],
                    config_.slab_count_small[k], config_.slab_count_large[k]);

            auto res = attach_and_map_remote_region(k, METADATA, remote_sl.total_size,
                reinterpret_cast<void*>(va_layout_.metadata_va[k]), 0, &metadata_handles_[k],
                config_.cc_default_);
            if (is_err(res)) {
                LOG_WARN("attach_new_processes: failed to attach P" << k << " metadata");
                continue;
            }
            metadata_regions_[k] = unwrap(res);
            last_seen_generation_[k] = current_gen;
            LOG_INFO("attach_new_processes: attached P" << k << " metadata");
        }
    }

    void clear_bootstrap_slot() {
        LOG_INFO("clear_bootstrap_slot: entering (block=" << bootstrap_block_
                 << " pid=" << rank_ << ")");
        if (bootstrap_block_ && rank_ >= 0) {
            int32_t my_pid = static_cast<int32_t>(::getpid());
            int32_t expected = my_pid;
            LOG_INFO("clear_bootstrap_slot: writing slots[" << rank_ << "]");
            bootstrap_block_->slots[rank_].pid.compare_exchange_strong(
                expected, 0, std::memory_order_acq_rel, std::memory_order_acquire);
            bootstrap_block_->slots[rank_].ready.store(0, std::memory_order_release);
            bootstrap_block_->slots[rank_].heartbeat_seq.store(0, std::memory_order_release);
#ifdef __aarch64__
            if (cc_mode_enabled().load(std::memory_order_relaxed)) {
                void* pid_addr = &bootstrap_block_->slots[rank_].pid;
                void* ready_addr = &bootstrap_block_->slots[rank_].ready;
                void* seq_addr = &bootstrap_block_->slots[rank_].heartbeat_seq;
                asm volatile("dc cvac, %0" : : "r"(pid_addr) : "memory");
                asm volatile("dc cvac, %0" : : "r"(ready_addr) : "memory");
                asm volatile("dc cvac, %0" : : "r"(seq_addr) : "memory");
                asm volatile("dsb sy" ::: "memory");
            }
#endif
            LOG_INFO("clear_bootstrap_slot: cleared slot " << rank_);
        }
    }

    // §9c: cleanup_bootstrap_mapping — munmap + close fd + decrement
    // bootstrap_refcount + conditional shm_detach_by_name.
    // For POSIX (is_single_node=true): just munmap + close fd (no
    // refcount, no detach — POSIX has no per-node borrow concept).
    // For UBSE (is_single_node=false): decrement bootstrap_refcount,
    // then munmap + close fd. If refcount==0 (last process on this
    // node with a bootstrap attach), call shm_detach_by_name.
    // For the lender's own node (self-map), the detach is a no-op at
    // OBMM level but still decrements the daemon's import_desc_cnt.
    //
    // The refcount decrement MUST happen BEFORE munmap — the pointer
    // into bootstrap shared memory is invalid after munmap.
    // The detach happens AFTER close_fd (UBSE returns internal error
    // 1005 if you detach while there's an active mmap on the
    // device-backed shm).
    // §9c: release_bootstrap_borrow — decrement refcount + close fd.
    // Does NOT munmap and does NOT shm_detach_by_name — those happen in
    // unmap_bootstrap_mapping() AFTER clear_bootstrap_slot().
    // UBSE requires munmap BEFORE shm_detach_by_name (error 1005 if
    // detach is called while an active mmap exists). So the detach info
    // (name + should_detach flag) is returned via out-params for the
    // caller to pass to unmap_bootstrap_mapping().
    void release_bootstrap_borrow(std::string& out_detach_name,
                                   bool& out_should_detach) {
        out_should_detach = false;
        if (bootstrap_block_ && !heap_id_.empty()) {
            out_detach_name = ShmProviderT::bootstrap_shm_name(heap_id_);
            if constexpr (!ShmProviderT::is_single_node) {
                if (my_node_index_ < MAX_PROCESSES) {
                    uint16_t bs_prev = bootstrap_block_
                        ->bootstrap_refcount[my_node_index_]
                        .fetch_sub(1, std::memory_order_acq_rel);
                    out_should_detach = (bs_prev == 1);
                }
            }
        }
        if (bootstrap_handle_ != ShmProviderT::INVALID_HANDLE) {
            ShmProviderT::shm_close_fd(bootstrap_handle_);
            bootstrap_handle_ = ShmProviderT::INVALID_HANDLE;
        }
    }

    // §9c: unmap_bootstrap_mapping — munmap + nullify + deferred detach.
    // Called AFTER clear_bootstrap_slot() (which needs bootstrap_block_
    // to be valid). munmap happens FIRST, then shm_detach_by_name
    // (UBSE: detach while active mmap → error 1005).
    // detach_name + should_detach are from release_bootstrap_borrow().
    void unmap_bootstrap_mapping(const std::string& detach_name,
                                 bool should_detach) {
        if (bootstrap_ptr_) {
            size_t bs_size = round_up_shm_size(BOOTSTRAP_SIZE);
            ::munmap(bootstrap_ptr_, bs_size);
            bootstrap_ptr_ = nullptr;
            bootstrap_block_ = nullptr;
        }
        if constexpr (!ShmProviderT::is_single_node) {
            if (should_detach && !detach_name.empty()) {
                ShmProviderT::shm_detach_by_name(detach_name);
            }
        }
    }

    // §9c: cleanup_bootstrap_mapping — convenience wrapper that calls
    // release_bootstrap_borrow() + unmap_bootstrap_mapping(). Used by
    // the POSIX path (where clear_bootstrap_slot() runs BEFORE this).
    // The UBSE path uses the split functions to keep bootstrap_block_
    // valid between borrow release and clear_bootstrap_slot().
    void cleanup_bootstrap_mapping() {
        std::string detach_name;
        bool should_detach = false;
        release_bootstrap_borrow(detach_name, should_detach);
        unmap_bootstrap_mapping(detach_name, should_detach);
    }

    // Resolve the UBSE slot_id of a logical node_index by scanning the
    // bootstrap slots for a live rank on that node. Returns 0 when the node
    // has no live rank (0 = unset slot id by bootstrap convention — callers
    // treat it as "cannot target this node").
    uint32_t my_node_index() const { return my_node_index_; }

    uint32_t node_slot_id_of(uint32_t node_index) const {
        if (!bootstrap_block_ || node_index >= MAX_PROCESSES) return 0;
        for (size_t k = 0; k < MAX_PROCESSES; ++k) {
            if (bootstrap_block_->slots[k].node_index.load(std::memory_order_acquire)
                    == node_index &&
                bootstrap_block_->slots[k].pid.load(std::memory_order_acquire) != 0) {
                return bootstrap_block_->slots[k].node_slot_id.load(std::memory_order_acquire);
            }
        }
        return 0;
    }

    // Liveness check for a rank's bootstrap slot, mirroring claim_rank's
    // dead-slot detection. Used by lookup_by_type to honor the V1 contract
    // "publisher exits → consumer lookup returns not-found (owner_process==-1)"
    // which the V2 registry rewrite dropped (entries are never lazily cleared
    // on owner death). Returns true iff the slot is occupied by a LIVE pid.
    //   - pid==0: slot free (owner exited and slot not yet reclaimed) → dead.
    //   - POSIX (is_single_node): kill(pid,0) is reliable.
    //   - UBSE cross-node: kill returns ESRCH for ALL cross-node procs, so use
    //     is_rank_dead_cross_node (the metadata-shm stage probe claim_rank uses).
    bool is_rank_alive(int rank) {
        if (!bootstrap_block_ || rank < 0 ||
            rank >= static_cast<int>(MAX_PROCESSES)) return false;
        int32_t pid = bootstrap_block_->slots[rank].pid.load(std::memory_order_acquire);
        if (pid == 0) return false;  // slot free
        if (pid == static_cast<int32_t>(::getpid())) return true;  // self
        if constexpr (ShmProviderT::is_single_node) {
            return !(::kill(pid, 0) == -1 && errno == ESRCH);
        } else {
            // Mirror claim_rank's dead-slot detection exactly. A subtle but
            // critical case: slot_node==0 (the rank's assign_node_index hasn't
            // completed yet — e.g. P1 just claimed its slot and hasn't run
            // assign_node_index to publish its node_slot_id). For a cross-node
            // alive rank, kill(pid,0) ALWAYS returns ESRCH (kernel can't see
            // cross-node pids). If we trust kill here we'd false-positive the
            // cross-node peer as dead → lookup_by_type returns not-found →
            // lookup_by_type_blocking times out (this broke published_example
            // and made ub_example/distributed_example crawl). claim_rank
            // handles this with a ubs_mem_shm_get double-check (the metadata
            // shm exists & is not DELETING for a starting-up rank); replicate
            // that here. Same-node alive: kill returns 0. Cross-node alive:
            // kill returns ESRCH but is_rank_dead_cross_node returns false.
            uint32_t slot_node = bootstrap_block_->slots[rank].node_slot_id
                .load(std::memory_order_acquire);
            if (slot_node != 0 && slot_node != local_node_slot_id_) {
                // Definitively cross-node — kill always returns ESRCH; probe
                // the metadata shm stage instead, same as claim_rank.
                return !ShmProviderT::is_rank_dead_cross_node(heap_id_, rank);
            }
            // Same node (slot_node == local_node_slot_id_), or slot_node==0
            // (assign_node_index not yet run). kill(pid,0) is reliable for
            // same-node; for the slot_node==0 cross-node startup window it
            // returns ESRCH, so double-check with is_rank_dead_cross_node.
            if (::kill(pid, 0) == 0) return true;  // same-node alive
            if (errno != ESRCH) return true;       // EPERM etc. → still alive
            // ESRCH: same-node dead, OR cross-node alive (slot_node==0 window).
            // Disambiguate: a same-node dead rank's metadata shm is gone/not-
            // exist; a cross-node alive rank's exists (CREATING/EXIST). Treat
            // "not dead cross-node" as alive.
            if (slot_node == 0) {
                return !ShmProviderT::is_rank_dead_cross_node(heap_id_, rank);
            }
            return false;  // same-node + ESRCH → dead
        }
    }

    // NodeDefault means "the creating rank's own node" — the historical
    // behavior, reproduced exactly (provider slot 0 = local).
    static constexpr uint32_t kNodeDefault = UINT32_MAX;

    Result<int> create_data_segment(int bracket, size_t requested_slabs,
                                    uint32_t provider_node = kNodeDefault) {
        // Resolve the logical node: default → my node; validate the target.
        uint32_t node = (provider_node == kNodeDefault) ? my_node_index_ : provider_node;
        if (node >= MAX_PROCESSES) {
            return Error(ErrorKind::Shm, "create_data_segment: invalid provider node");
        }
        // Resolve the provider slot for the ShmProvider layer. 0 = local
        // (default) — bit-identical to the pre-node-targeting path.
        uint32_t provider_slot_id = 0;
        if (node != my_node_index_) {
            provider_slot_id = node_slot_id_of(node);
            if (provider_slot_id == 0) {
                LOG_WARN("create_data_segment: no live rank on node " << node
                         << " — cannot provision remotely");
                return Error(ErrorKind::Shm, "no live rank on target node");
            }
        }

        int seg_idx = static_cast<int>(segments_[rank_][bracket].size());

        // AR-24 (c)+(d): heap-level coherence switch — new data segments are
        // created cacheable when config_.cc_default_ is set (default per
        // ub_feature probe; see Config::cc_default_ for the full contract).
        // cc_effective reports the REAL coherence after the provider's
        // graceful-fallback decision; we record it in the SegmentDescriptor
        // so borrowers always match the actual backing (CC vs NC open).
        bool cc_requested = config_.cc_default_;
        bool cc_effective = cc_requested;

        size_t seg_size;
        if (bracket == 0) {
            auto sl = SegmentLayout<Small>::compute(requested_slabs);
            seg_size = sl.total_size;
        } else if (bracket == 1) {
            auto sl = SegmentLayout<Large>::compute(requested_slabs);
            seg_size = sl.total_size;
        } else {
            seg_size = requested_slabs * HugeSize::SLAB_SIZE;
        }

        uintptr_t va = segment_va(rank_, bracket, seg_idx);
        RegionType rt = static_cast<RegionType>(bracket + 1);

        SegmentEntry entry;
        auto res = create_and_map_own_region(rt, seg_size,
            reinterpret_cast<void*>(va), seg_idx, &entry.handle, provider_slot_id,
            cc_requested, &cc_effective);
        if (is_err(res)) return unwrap_err(res);
        // AR-24: if a CC create was requested but the provider degraded to NC,
        // flip the heap-level switch OFF so subsequent segments skip the CC
        // attempt entirely (no per-segment retry cost). The fabric either
        // supports CC or it does not — one rejection answers for the whole
        // heap. (Campaign phase will re-probe; Code phase degrades globally.)
        if (cc_requested && !cc_effective) {
            LOG_WARN("AR-24: CC degraded to NC for " << ShmProviderT::shm_name(heap_id_, rank_, rt, seg_idx)
                     << " — disabling CC for this heap (UBALLOC_COHERENCE was cc)");
            config_.cc_default_ = false;
        }
        entry.region = unwrap(res);
        segments_[rank_][bracket].push_back(std::move(entry));

        char* seg_base = static_cast<char*>(data_address(rank_, bracket, seg_idx));
        if (seg_base) {
            SegmentHeader* hdr = reinterpret_cast<SegmentHeader*>(seg_base);
            hdr->live_slab_count.store(0, std::memory_order_release);
            hdr->free_since_ns.store(0, std::memory_order_release);
        }

        SegmentDirectory* dir = segment_directory(rank_, bracket);
        if (dir) {
            dir->count.store(static_cast<uint32_t>(seg_idx) + 1, std::memory_order_release);
#ifdef __aarch64__
            if (cc_mode_enabled().load(std::memory_order_relaxed)) {
                void* count_addr = &dir->count;
                asm volatile("dc cvac, %0" : : "r"(count_addr) : "memory");
            }
#endif
            if (static_cast<size_t>(seg_idx) < MAX_SEGMENTS) {
                std::string name = ShmProviderT::shm_name(heap_id_, rank_, rt, seg_idx);
                std::strncpy(dir->descs[seg_idx].name, name.c_str(), 63);
                dir->descs[seg_idx].name[63] = '\0';
                dir->descs[seg_idx].total_size = seg_size;
                dir->descs[seg_idx].slab_count = requested_slabs;
                dir->descs[seg_idx].provider_node = node;
                dir->descs[seg_idx].coherence_flags =
                    cc_effective ? SegmentDescriptor::COHERENCE_CC
                                 : SegmentDescriptor::COHERENCE_NC;
                dir->descs[seg_idx].crc32 = dir->descs[seg_idx].compute_checksum();
                dir->descs[seg_idx].ready.store(1, std::memory_order_release);
#ifdef __aarch64__
                if (cc_mode_enabled().load(std::memory_order_relaxed)) {
                    char* desc = reinterpret_cast<char*>(&dir->descs[seg_idx]);
                    for (size_t off = 0; off < sizeof(SegmentDescriptor); off += 64) {
                        asm volatile("dc cvac, %0" : : "r"(desc + off) : "memory");
                    }
                    asm volatile("dsb sy" ::: "memory");
                }
#endif
            }
        }

        LOG_INFO("create_data_segment: bracket=" << bracket << " seg=" << seg_idx
                 << " slabs=" << requested_slabs << " size=" << seg_size
                 << " provider_node=" << node);

        requested_from_os_bytes_ += entry.region.size;

        return seg_idx;
    }

    void detach_segment(int bracket, int seg_idx) {
        if (rank_ < 0 || bracket < 0 || bracket >= DATA_BRACKETS) return;
        if (seg_idx < 0 || seg_idx >= static_cast<int>(segments_[rank_][bracket].size())) return;

        SegmentEntry& entry = segments_[rank_][bracket][seg_idx];
        if (entry.state != SegmentEntry::State::LIVE) return;

        // Re-check live_slab_count under no lock: scan_all_segments_collect
        // (ReclaimThread) may have enqueued this segment for detach based on
        // a stale live_slab_count==0 reading; between collect and execute,
        // an allocation may have bumped it back above 0. Detaching a segment
        // with live slabs would leak those slabs AND, on UBSE, leave the
        // device fd open (Bug 2) → shm_unlink fails (1005).
        if (bracket < 2) {
            char* seg_base = static_cast<char*>(entry.region.address);
            if (seg_base) {
                SegmentHeader* hdr = reinterpret_cast<SegmentHeader*>(seg_base);
                if (hdr->live_slab_count.load(std::memory_order_acquire) > 0) {
                    return;  // Re-acquired between collect and execute.
                }
            }
        }

        entry.state = SegmentEntry::State::DETACHING;

        char* seg_base = static_cast<char*>(entry.region.address);
        if (seg_base) {
            SegmentHeader* hdr = reinterpret_cast<SegmentHeader*>(seg_base);
            (void)hdr;

            if (bracket == 0) {
                auto sl = SegmentLayout<Small>::compute(SegmentLayout<Small>::virtual_slabs_per_segment());
                SlabLocal<Small>* slab_arr = reinterpret_cast<SlabLocal<Small>*>(seg_base + sl.slab_local_offset);
                for (size_t i = 0; i < sl.slab_count; ++i) {
                    slab_arr[i].detached.store(1, std::memory_order_release);
                }
            } else if (bracket == 1) {
                auto sl = SegmentLayout<Large>::compute(SegmentLayout<Large>::virtual_slabs_per_segment());
                SlabLocal<Large>* slab_arr = reinterpret_cast<SlabLocal<Large>*>(seg_base + sl.slab_local_offset);
                for (size_t i = 0; i < sl.slab_count; ++i) {
                    slab_arr[i].detached.store(1, std::memory_order_release);
                }
            }
        }

        // On UBSE, we CANNOT munmap here — the inline reclaim check
        // runs inside allocate()/free(), and the caller may access slab
        // metadata through *slabs after the reclaim returns. Munmap'ing
        // here would leave dangling pointers.
        // Instead: just close the fd and mark slabs detached. The actual
        // munmap + shm_detach_by_name happens in delete_segment (when
        // decay2 expires), which is called from a SEPARATE reclaim cycle
        // (not inline in allocate/free).
        if (entry.handle != ShmProviderT::INVALID_HANDLE) {
            if constexpr (ShmProviderT::is_single_node) {
                ShmProviderT::shm_close_fd(entry.handle);
                entry.handle = ShmProviderT::INVALID_HANDLE;
            }
            // UBSE: keep entry.handle VALID — the device fd is closed
            // later in delete_segment (decay2, after anon remap so the
            // fault handler can still rescue Window A faults during the
            // munmap window) or in detach_all_regions (reset, via
            // detach_with_refcount). Clobbering the handle here would
            // leak the device fd AND cause detach_all_regions to skip
            // detach_with_refcount (handle==INVALID guard), leaving the
            // node-level borrow unreleased → shm_unlink fails (1005).
        }

        SegmentDirectory* dir = segment_directory(rank_, bracket);
        if (dir && seg_idx < static_cast<int>(MAX_SEGMENTS)) {
            dir->descs[seg_idx].ready.store(0, std::memory_order_release);
        }

        entry.detached_since_ns = steady_now_ns();
        entry.state = SegmentEntry::State::DETACHED;
        total_detached_count_++;

        // Detailed detach log
        {
            char* seg_base = static_cast<char*>(entry.region.address);
            SegmentHeader* hdr = seg_base ? reinterpret_cast<SegmentHeader*>(seg_base) : nullptr;
            uint64_t idle_ns = hdr ? (steady_now_ns() - hdr->free_since_ns.load(std::memory_order_relaxed)) : 0;
            size_t slab_count = 0;
            SegmentDirectory* log_dir = segment_directory(rank_, bracket);
            if (log_dir && seg_idx < static_cast<int>(MAX_SEGMENTS)) {
                slab_count = log_dir->descs[seg_idx].slab_count;
            }
            if (slab_count == 0) {
                if (bracket == 0) slab_count = SegmentLayout<Small>::compute(
                    SegmentLayout<Small>::virtual_slabs_per_segment()).slab_count;
                else if (bracket == 1) slab_count = SegmentLayout<Large>::compute(
                    SegmentLayout<Large>::virtual_slabs_per_segment()).slab_count;
            }

            LOG_INFO("[RECLAIM] DETACH bracket=" << bracket
                     << " seg=" << seg_idx
                     << " slab_count=" << slab_count
                     << " live_slab_count=" << (hdr ? hdr->live_slab_count.load(std::memory_order_relaxed) : 0)
                     << " idle_ns=" << idle_ns
                     << " decay1_ns=" << decay1_ns_
                     << " state=LIVE→DETACHED"
                     << " va=0x" << std::hex << reinterpret_cast<uintptr_t>(entry.region.address) << std::dec);
        }
    }

    void delete_segment(int bracket, int seg_idx) {
        if (rank_ < 0 || bracket < 0 || bracket >= DATA_BRACKETS) return;
        if (seg_idx < 0 || seg_idx >= static_cast<int>(segments_[rank_][bracket].size())) return;

        SegmentEntry& entry = segments_[rank_][bracket][seg_idx];
        if (entry.state != SegmentEntry::State::DETACHED) return;

        entry.state = SegmentEntry::State::RETURNING;

        RegionType rt = static_cast<RegionType>(bracket + 1);
        std::string name = ShmProviderT::shm_name(heap_id_, rank_, rt, seg_idx);

        if constexpr (!ShmProviderT::is_single_node) {
            void* addr = entry.region.address;
            size_t size = entry.region.size;

            if (addr && size > 0) {
                // NOTE: fault-handler entry and device fd are intentionally
                // STILL VALID here — they rescue Window A faults (see above).

                ::munmap(addr, size);

                // Re-mmap anonymous at the same address (MAP_FIXED) so the
                // slab layer can safely access SlabLocal. The new mapping
                // is zero-filled; we set detached=1 + next=0 + sparse=0
                // so pop skips these slabs and peek/pop validation treats
                // the transient zero-page window as stale (nullptr/retry).
                void* new_addr = ::mmap(addr, size, PROT_READ | PROT_WRITE,
                                        MAP_ANONYMOUS | MAP_PRIVATE | MAP_FIXED,
                                        -1, 0);
                if (new_addr != MAP_FAILED) {
                    char* seg_base = static_cast<char*>(new_addr);
                    if (bracket == 0) {
                        auto sl = SegmentLayout<Small>::compute(
                            SegmentLayout<Small>::virtual_slabs_per_segment());
                        SlabLocal<Small>* slab_arr =
                            reinterpret_cast<SlabLocal<Small>*>(
                                seg_base + sl.slab_local_offset);
                        for (size_t i = 0; i < sl.slab_count; ++i) {
                            slab_arr[i].next.store(0, std::memory_order_relaxed);
                            slab_arr[i].detached.store(1, std::memory_order_release);
                            slab_arr[i].free.sparse = 0;
                            slab_arr[i].free.count = 0;
                        }
                    } else if (bracket == 1) {
                        auto sl = SegmentLayout<Large>::compute(
                            SegmentLayout<Large>::virtual_slabs_per_segment());
                        SlabLocal<Large>* slab_arr =
                            reinterpret_cast<SlabLocal<Large>*>(
                                seg_base + sl.slab_local_offset);
                        for (size_t i = 0; i < sl.slab_count; ++i) {
                            slab_arr[i].next.store(0, std::memory_order_relaxed);
                            slab_arr[i].detached.store(1, std::memory_order_release);
                            slab_arr[i].free.sparse = 0;
                            slab_arr[i].free.count = 0;
                        }
                    }
                } else {
                    LOG_ERROR("delete_segment: re-mmap anonymous failed, "
                             << "bracket=" << bracket << " seg=" << seg_idx
                             << " errno=" << errno
                             << " (original mapping already munmapped; "
                             << "continuing would SIGSEGV)");
                }

                // Close device fd. fh_invalidate_segment closes the fd
                // it cached; we also close entry.handle if not already.
                fh_invalidate_segment(reinterpret_cast<uintptr_t>(addr));
                if (entry.handle != ShmProviderT::INVALID_HANDLE) {
                    ShmProviderT::shm_close_fd(entry.handle);
                    entry.handle = ShmProviderT::INVALID_HANDLE;
                }
            }

            // Now safe to detach the borrow (no active device mmap — the
            // mapping is now anonymous, not device-backed).
            ShmProviderT::shm_detach_by_name(name);
        }

        // shm_unlink internally does detach + retry shm_delete for 1s.
        // On UBSE, the daemon processes detach asynchronously, so we
        // poll shm_exists for up to 2s after shm_unlink returns.
        ShmProviderT::shm_unlink(name);

        if constexpr (!ShmProviderT::is_single_node) {
            // UBSE: shm_unlink does detach + retry shm_delete internally.
            // Check once if the delete completed; if not, leave as
            // DETACHED for next scan to retry. Do NOT poll in the hot
            // path (SYNC mode) — it blocks malloc/free for up to 2s.
            if (!ShmProviderT::shm_exists(name)) {
                returned_to_os_bytes_ += entry.region.size;
                entry.state = SegmentEntry::State::RETURNED;
                total_returned_count_++;
                {
                    uint64_t detached_ns = steady_now_ns() - entry.detached_since_ns;
                    LOG_INFO("[RECLAIM] DELETE bracket=" << bracket
                             << " seg=" << seg_idx
                             << " detached_ns=" << detached_ns
                             << " decay2_ns=" << decay2_ns_
                             << " shm_name=" << name
                             << " shm_delete_result=OK"
                             << " state=DETACHED→RETURNED"
                             << " returned_bytes=" << entry.region.size);
                }
                return;
            }
            LOG_INFO("delete_segment: shm_delete pending, bracket=" << bracket
                     << " seg=" << seg_idx);
            entry.state = SegmentEntry::State::DETACHED;
            return;
        }

        // POSIX path: shm_unlink is immediate, segment is RETURNED.
        returned_to_os_bytes_ += entry.region.size;
        entry.state = SegmentEntry::State::RETURNED;
        total_returned_count_++;

        // Detailed delete log
        {
            uint64_t detached_ns = steady_now_ns() - entry.detached_since_ns;
            LOG_INFO("[RECLAIM] DELETE bracket=" << bracket
                     << " seg=" << seg_idx
                     << " detached_ns=" << detached_ns
                     << " decay2_ns=" << decay2_ns_
                     << " shm_name=" << name
                     << " shm_delete_result=OK"
                     << " state=DETACHED→RETURNED"
                     << " returned_bytes=" << entry.region.size);
        }
    }

    void check_one_segment_for_reclaim(int bracket) {
        if (!return_enabled_ || rank_ < 0) return;
        if (bracket < 0 || bracket >= 2) return;

        size_t& cursor = (bracket == 0) ? reclaim_scan_small_cursor_ : reclaim_scan_large_cursor_;
        auto& segs = segments_[rank_][bracket];
        if (segs.empty()) return;

        size_t idx = cursor % segs.size();
        cursor++;

        SegmentEntry& entry = segs[idx];
        auto state = entry.state;
        if (state != SegmentEntry::State::LIVE && state != SegmentEntry::State::DETACHED) return;

        uint64_t now = steady_now_ns();

        if (state == SegmentEntry::State::LIVE) {
            char* seg_base = static_cast<char*>(entry.region.address);
            if (!seg_base) return;
            SegmentHeader* hdr = reinterpret_cast<SegmentHeader*>(seg_base);
            if (hdr->live_slab_count.load(std::memory_order_acquire) > 0) return;
            uint64_t since = hdr->free_since_ns.load(std::memory_order_acquire);
            if (since == 0 || now - since < decay1_ns_) return;
            detach_segment(bracket, static_cast<int>(idx));
        } else if (state == SegmentEntry::State::DETACHED) {
            uint64_t since = entry.detached_since_ns;
            if (since == 0 || now - since < decay2_ns_) return;
            delete_segment(bracket, static_cast<int>(idx));
        }
    }

    void return_segment_purge() {
        if (rank_ < 0) return;
        // Only Small/Large brackets have SegmentHeader (live_slab_count).
        // Huge bracket (b==2) has a different memory layout — accessing
        // it as SegmentHeader is UB/SIGSEGV.
        for (int b = 0; b < 2; ++b) {
            for (size_t s = 0; s < segments_[rank_][b].size(); ++s) {
                auto& entry = segments_[rank_][b][s];
                if (entry.state == SegmentEntry::State::LIVE) {
                    char* seg_base = static_cast<char*>(entry.region.address);
                    if (seg_base) {
                        SegmentHeader* hdr = reinterpret_cast<SegmentHeader*>(seg_base);
#ifdef __aarch64__
                        if (cc_mode_enabled().load(std::memory_order_relaxed)) {
                            asm volatile("dc civac, %0" : : "r"(&hdr->live_slab_count) : "memory");
                        }
            asm volatile("dsb sy" ::: "memory");
#endif
                        if (hdr->live_slab_count.load(std::memory_order_acquire) == 0) {
                            detach_segment(b, static_cast<int>(s));
                            delete_segment(b, static_cast<int>(s));
                        }
                    }
                } else if (entry.state == SegmentEntry::State::DETACHED) {
                    delete_segment(b, static_cast<int>(s));
                }
            }
        }
    }

    // Collected actions for deferred execution outside the lock.
    struct PendingAction {
        int bracket;
        int seg_idx;
        bool is_delete;  // false = detach, true = delete
    };
    struct BorrowerAction {
        int lender_rank;
        int bracket;
        int seg_idx;
    };
    struct ScanActions {
        std::vector<PendingAction> pending;
        std::vector<BorrowerAction> borrower_detach;
        std::vector<BorrowerAction> borrower_check;
        uint64_t now;
    };

    // Phase 1-3: collect segments that need action (fast, no I/O).
    // Runs under reclaim_lock — microsecond-level hold.
    ScanActions scan_all_segments_collect() {
        ScanActions actions;
        actions.now = steady_now_ns();
        uint64_t now = actions.now;

        // Phase 1+2: own segments LIVE→DETACHED (decay1) / DETACHED→RETURNED (decay2)
        // Only Small/Large brackets have SegmentHeader (live_slab_count).
        // Huge bracket (b==2) has a different memory layout.
        for (int b = 0; b < 2; ++b) {
            auto& segs = segments_[rank_][b];
            for (size_t idx = 0; idx < segs.size(); ++idx) {
                auto& entry = segs[idx];
                auto state = entry.state;
                if (state == SegmentEntry::State::LIVE) {
                    char* seg_base = static_cast<char*>(entry.region.address);
                    if (!seg_base) continue;
                    SegmentHeader* hdr = reinterpret_cast<SegmentHeader*>(seg_base);
                    if (hdr->live_slab_count.load(std::memory_order_acquire) > 0) continue;
                    uint64_t since = hdr->free_since_ns.load(std::memory_order_acquire);
                    if (since == 0 || now - since < decay1_ns_) continue;
                    actions.pending.push_back({b, static_cast<int>(idx), false});
                } else if (state == SegmentEntry::State::DETACHED) {
                    uint64_t since = entry.detached_since_ns;
                    if (since == 0 || now - since < decay2_ns_) continue;
                    actions.pending.push_back({b, static_cast<int>(idx), true});
                }
            }
        }

        // Phase 3a: stale-peer borrow cleanup.
        // For each peer whose heartbeat is stale, collect every LIVE
        // segment we are borrowing from it into borrower_detach. The
        // execute loop munmaps + closes our fd + marks DETACHED, which
        // releases our local resources (VA + fd). On UBSE,
        // detach_with_refcount also releases the node-level borrow,
        // which unblocks the dead lender's wait_for_unreferenced.
        //
        // Phase 3a runs BEFORE Phase 3b so that segments we collect
        // here are skipped by Phase 3b's `seg.state == LIVE` check on
        // the same scan iteration (Phase 3b would have skipped them
        // anyway since the execute loop sets state=DETACHED, but
        // running 3a first means the action list isn't duplicated).
        for (int k = 0; k < total_processes_; ++k) {
            if (k == rank_) continue;
            if (!is_peer_heartbeat_stale(k, now)) continue;
            // Same-node peers: double-check with kill(pid,0) before
            // force-detaching. This avoids false positives from SIGSTOP
            // or scheduler stalls on same-node deployments where
            // kill(pid,0) is reliable. Cross-node peers (UBSE) cannot
            // be kill-checked (ESRCH for all cross-node PIDs), so they
            // rely on heartbeat-stale alone.
            int32_t peer_pid = bootstrap_block_->slots[k].pid.load(
                std::memory_order_acquire);
            if (peer_pid != 0 && peer_pid != static_cast<int32_t>(::getpid())) {
                if (::kill(peer_pid, 0) == 0 || errno != ESRCH) {
                    // Peer is alive (same node) — skip despite stale heartbeat.
                    // Could be SIGSTOP, scheduler stall, or transient.
                    continue;
                }
            }
            LOG_WARN("scan_all_segments: P" << k
                     << " heartbeat stale — force-detaching its borrows");
            for (int b = 0; b < DATA_BRACKETS; ++b) {
                int avail = static_cast<int>(segments_[k][b].size());
                for (int s = 0; s < avail; ++s) {
                    auto& seg = segments_[k][b][s];
                    if (seg.state == SegmentEntry::State::LIVE) {
                        actions.borrower_detach.push_back({k, b, s});
                    }
                }
            }
        }

        // Phase 3: borrower-side cleanup — collect remote segments whose
        // lender has detached (ready==0).
        for (int k = 0; k < total_processes_; ++k) {
            if (k == rank_) continue;
            for (int b = 0; b < DATA_BRACKETS; ++b) {
                SegmentDirectory* dir = segment_directory(k, b);
                if (!dir) continue;
                int avail = static_cast<int>(segments_[k][b].size());
                for (int s = 0; s < avail; ++s) {
                    auto& seg = segments_[k][b][s];
                    if (seg.state == SegmentEntry::State::LIVE) {
                        if (reinterpret_cast<const volatile uint32_t*>(
                                &dir->descs[s].ready)[0] != 0) continue;
                        actions.borrower_detach.push_back({k, b, s});
                    } else if (seg.state == SegmentEntry::State::DETACHED) {
                        actions.borrower_check.push_back({k, b, s});
                    }
                }
            }
        }

        return actions;
    }

    // Execute collected actions (slow, I/O). Runs WITHOUT reclaim_lock.
    void scan_all_segments_execute(ScanActions& actions) {
        uint64_t now = actions.now;

        // Execute own-segment detach/delete.
        for (auto& a : actions.pending) {
            if (a.is_delete) {
                delete_segment(a.bracket, a.seg_idx);
            } else {
                detach_segment(a.bracket, a.seg_idx);
            }
        }

        // Execute borrower-side cleanup.
        for (auto& a : actions.borrower_detach) {
            auto& seg = segments_[a.lender_rank][a.bracket][a.seg_idx];
            if (seg.state != SegmentEntry::State::LIVE) continue;
            RegionType rt = static_cast<RegionType>(a.bracket + 1);
            if (seg.region.address && seg.region.size > 0) {
                ::munmap(seg.region.address, seg.region.size);
                seg.region.address = nullptr;
                seg.region.size = 0;
            }
            if (seg.handle != ShmProviderT::INVALID_HANDLE) {
                detach_with_refcount(a.lender_rank, rt, a.seg_idx, seg.handle);
                seg.handle = ShmProviderT::INVALID_HANDLE;
            }
            seg.state = SegmentEntry::State::DETACHED;
            seg.detached_since_ns = now;
        }
        for (auto& a : actions.borrower_check) {
            auto& seg = segments_[a.lender_rank][a.bracket][a.seg_idx];
            if (seg.state != SegmentEntry::State::DETACHED) continue;
            RegionType rt = static_cast<RegionType>(a.bracket + 1);
            std::string name = ShmProviderT::shm_name(heap_id_, a.lender_rank,
                static_cast<int>(rt), a.seg_idx);
            bool exists = ShmProviderT::shm_exists(name);
            if (!exists) {
                seg.state = SegmentEntry::State::RETURNED;
            }
        }

        // Phase 4: borrower-side cleanup for uffd-lazy-attached segments.
        {
            std::lock_guard<std::mutex> lk(g_uffd_attached_mtx);
            for (auto it = g_uffd_attached.begin(); it != g_uffd_attached.end(); ) {
                auto& e = *it;
                int k = e.lender_rank;
                int b = e.region_type - 1;
                if (k < 0 || k >= total_processes_ || b < 0 || b >= 2) { ++it; continue; }

                SegmentDirectory* dir = segment_directory(k, b);
                if (!dir || e.seg_idx >= static_cast<int>(MAX_SEGMENTS)) { ++it; continue; }

                if (reinterpret_cast<const volatile uint32_t*>(
                        &dir->descs[e.seg_idx].ready)[0] == 0) {
                    if (e.addr && e.size > 0) {
                        ::munmap(e.addr, e.size);
                        e.addr = nullptr;
                        e.size = 0;
                    }
                    if (e.size > 0 || e.handle_buf[0] != 0) {
                        ShmHandle h;
                        std::memcpy(&h, e.handle_buf, sizeof(ShmHandle));
                        if (h != ShmProviderT::INVALID_HANDLE) {
                            ShmProviderT::shm_close_fd(h);
                        }
                    }
                    RegionType rt = static_cast<RegionType>(e.region_type);
                    std::string name = ShmProviderT::shm_name(heap_id_, k,
                        static_cast<int>(rt), e.seg_idx);
                    ShmProviderT::shm_detach_by_name(name);
                    it = g_uffd_attached.erase(it);
                } else {
                    ++it;
                }
            }
        }

        // Periodic [RECLAIM-STATS] log.
        if (uballoc::reclaim_stats_enabled().load(std::memory_order_relaxed) &&
            ++scan_count_since_stats_ >= log_stats_interval_) {
            scan_count_since_stats_ = 0;
            ReturnStats s = return_stats();
            uint64_t held = (s.requested_from_os_bytes >= s.returned_to_os_bytes)
                ? (s.requested_from_os_bytes - s.returned_to_os_bytes) : 0;
            uint64_t in_use = (s.allocated_to_app_bytes >= s.freed_from_app_bytes)
                ? (s.allocated_to_app_bytes - s.freed_from_app_bytes) : 0;
            double eff = (held > 0) ? 100.0 * static_cast<double>(in_use) / static_cast<double>(held) : 0.0;
            LOG_INFO("[RECLAIM-STATS]"
                     << " held=" << held / (1024 * 1024) << "MB"
                     << " in_use=" << in_use / (1024 * 1024) << "MB"
                     << " efficiency=" << eff << "%"
                     << " live=" << s.segments_live
                     << " detached=" << s.segments_detached
                     << " returned=" << s.segments_returned
                     << " total_detached=" << s.total_detached_count
                     << " total_returned=" << s.total_returned_count);
        }
    }

    // Accessors for ReclaimThread to read decay timers and find pending work.
    uint64_t decay1_ns() const { return decay1_ns_; }
    uint64_t decay2_ns() const { return decay2_ns_; }
    bool return_enabled() const { return return_enabled_; }

    // Compute next earliest deadline (ns since epoch) for ReclaimThread's
    // jemalloc-style sleep. Returns UINT64_MAX if no pending work.
    uint64_t compute_next_reclaim_deadline_ns() const {
        if (!return_enabled_ || rank_ < 0) return UINT64_MAX;
        uint64_t earliest = UINT64_MAX;

        // Only Small/Large brackets have SegmentHeader (live_slab_count).
        for (int b = 0; b < 2; ++b) {
            const auto& segs = segments_[rank_][b];
            for (const auto& entry : segs) {
                if (entry.state == SegmentEntry::State::DETACHED) {
                    uint64_t deadline = entry.detached_since_ns + decay2_ns_;
                    if (deadline < earliest) earliest = deadline;
                } else if (entry.state == SegmentEntry::State::LIVE) {
                    const char* seg_base = static_cast<const char*>(entry.region.address);
                    if (!seg_base) continue;
                    const SegmentHeader* hdr = reinterpret_cast<const SegmentHeader*>(seg_base);
                    if (hdr->live_slab_count.load(std::memory_order_acquire) == 0) {
                        uint64_t since = hdr->free_since_ns.load(std::memory_order_acquire);
                        if (since > 0) {
                            uint64_t deadline = since + decay1_ns_;
                            if (deadline < earliest) earliest = deadline;
                        }
                    }
                }
            }
        }
        return earliest;
    }

    ReturnStats return_stats() const {
        ReturnStats stats;
        if (rank_ < 0) return stats;
        for (int b = 0; b < DATA_BRACKETS; ++b) {
            for (size_t s = 0; s < segments_[rank_][b].size(); ++s) {
                auto state = segments_[rank_][b][s].state;
                if (state == SegmentEntry::State::LIVE) stats.segments_live++;
                else if (state == SegmentEntry::State::DETACHED) stats.segments_detached++;
                else if (state == SegmentEntry::State::RETURNED) stats.segments_returned++;
            }
        }
        stats.total_detached_count = total_detached_count_;
        stats.total_returned_count = total_returned_count_;
        stats.requested_from_os_bytes = requested_from_os_bytes_;
        stats.returned_to_os_bytes = returned_to_os_bytes_;
        stats.allocated_to_app_bytes = uballoc::stats_allocated_to_app().load(std::memory_order_relaxed);
        stats.freed_from_app_bytes = uballoc::stats_freed_from_app().load(std::memory_order_relaxed);
        uint64_t held = (stats.requested_from_os_bytes >= stats.returned_to_os_bytes)
            ? (stats.requested_from_os_bytes - stats.returned_to_os_bytes) : 0;
        uint64_t in_use = (stats.allocated_to_app_bytes >= stats.freed_from_app_bytes)
            ? (stats.allocated_to_app_bytes - stats.freed_from_app_bytes) : 0;
        stats.fragmentation_ratio = (in_use > 0) ? (double)held / in_use : 0.0;
        return stats;
    }

    Result<int> attach_data_segment(int remote_pid, int bracket, int seg_idx) {
        RegionType rt = static_cast<RegionType>(bracket + 1);
        uintptr_t va = segment_va(remote_pid, bracket, seg_idx);

        SegmentDirectory* dir = segment_directory(remote_pid, bracket);
        if (!dir || seg_idx >= static_cast<int>(dir->count.load(std::memory_order_acquire))) {
            return Error(ErrorKind::Shm, "segment not ready");
        }

        size_t seg_size = dir->descs[seg_idx].total_size;
        if (seg_size == 0) return Error(ErrorKind::Shm, "segment size is 0");

        // Verify CRC after ready==1 (caller checked). If mismatch,
		// treat as not-ready (torn write / corruption).
        uint32_t stored_crc = dir->descs[seg_idx].crc32;
        uint32_t actual_crc = dir->descs[seg_idx].compute_checksum();
        if (stored_crc != actual_crc) {
            LOG_WARN("attach_data_segment: P" << remote_pid << " seg=" << seg_idx
                     << " CRC mismatch (stored=0x" << std::hex << stored_crc
                     << " actual=0x" << actual_crc << std::dec << ") — skipping");
            return Error(ErrorKind::Shm, "segment descriptor CRC mismatch");
        }

        size_t effective_size = round_up_shm_size(seg_size);
        std::string name = ShmProviderT::shm_name(heap_id_, remote_pid, static_cast<int>(rt), seg_idx);
        // §9a: Use attach_with_refcount (optimistic increment BEFORE attach).
        // On mmap failure below, detach_with_refcount decrements and
        // conditionally calls shm_detach_by_name (only when refcount==0).
        // AR-24: match the lender's recorded coherence contract.
        bool cc = (dir->descs[seg_idx].coherence_flags == SegmentDescriptor::COHERENCE_CC);
        auto handle_res = attach_with_refcount(remote_pid, rt, seg_idx, cc);
        if (is_err(handle_res)) return unwrap_err(handle_res);
        ShmHandle handle = unwrap(handle_res);

        // Register with the fault handler BEFORE the mmap. This ensures that
        // if another thread faults on the segment VA between the fd-open and
        // the mmap (the eager-attach race window), the handler can use the
        // cached fd to mmap the segment. No-op if the handler isn't active.
        fh_register_segment(va, effective_size,
                            ShmProviderT::shm_handle_fd(handle),
                            /*already_attached=*/false);

        int flags = MAP_SHARED | (va_reserved_ ? MAP_FIXED : MAP_FIXED_NOREPLACE);
        if (detect_overcommit() && rt >= DATA_SMALL) {
            flags |= MAP_NORESERVE;
        }

        void* ptr = ::mmap(reinterpret_cast<void*>(va), effective_size,
                           PROT_READ | PROT_WRITE, flags,
                           ShmProviderT::shm_handle_fd(handle), 0);
        if (ptr == MAP_FAILED) {
            LOG_WARN("attach_data_segment mmap failed for " << name
                      << " at VA " << reinterpret_cast<void*>(va)
                      << ": " << strerror(errno));
            // §9a: detach_with_refcount (NOT shm_close) on mmap failure.
            // shm_close would call shm_detach unconditionally, releasing
            // the node borrow even when other procs on the same node
            // still hold an attach.
            detach_with_refcount(remote_pid, rt, seg_idx, handle);
            return Error(ErrorKind::Mmap, std::error_code(errno, std::system_category()));
        }

        // Mark the segment as attached in the fault handler registry.
        // The eager mmap just succeeded, so the handler now knows this
        // segment is backed.
        fh_mark_attached(va);

        SegmentEntry entry;
        entry.region.id = RegionId(name);
        entry.region.address = ptr;
        entry.region.size = effective_size;
        entry.region.capacity = effective_size;
        entry.region.created = false;
        entry.handle = handle;

        while (static_cast<int>(segments_[remote_pid][bracket].size()) <= seg_idx) {
            segments_[remote_pid][bracket].push_back(SegmentEntry());
        }
        segments_[remote_pid][bracket][seg_idx] = std::move(entry);

        LOG_INFO("attach_data_segment: pid=" << remote_pid << " bracket=" << bracket
                 << " seg=" << seg_idx << " addr=" << ptr);
        return seg_idx;
    }

    void check_remote_segments() {
        for (int k = 0; k < total_processes_; ++k) {
            if (k == rank_) continue;
            for (int b = 0; b < DATA_BRACKETS; ++b) {
                SegmentDirectory* dir = segment_directory(k, b);
                if (!dir) continue;
#ifdef __aarch64__
                if (cc_mode_enabled().load(std::memory_order_relaxed)) {
                    void* count_addr = &dir->count;
                    asm volatile("dc civac, %0" : : "r"(count_addr) : "memory");
                }
            asm volatile("dsb sy" ::: "memory");
#endif
                uint32_t dir_count = reinterpret_cast<const volatile uint32_t*>(&dir->count)[0];
                int current = static_cast<int>(segments_[k][b].size());
                for (int s = current; s < static_cast<int>(dir_count); ++s) {
#ifdef __aarch64__
                    if (cc_mode_enabled().load(std::memory_order_relaxed)) {
                        char* desc = reinterpret_cast<char*>(&dir->descs[s]);
                        for (size_t off = 0; off < sizeof(SegmentDescriptor); off += 64) {
                            asm volatile("dc civac, %0" : : "r"(desc + off) : "memory");
                        }
                    }
            asm volatile("dsb sy" ::: "memory");
#endif
                    if (reinterpret_cast<const volatile uint32_t*>(&dir->descs[s].ready)[0] == 1) {
                        auto res = attach_data_segment(k, b, s);
                        if (is_err(res)) {
                            LOG_WARN("check_remote_segments: failed to attach P" << k
                                     << " bracket=" << b << " seg=" << s);
                        }
                    }
                }
                int avail = static_cast<int>(segments_[k][b].size());
                for (int s = 0; s < avail; ++s) {
                    auto& seg = segments_[k][b][s];

                    RegionType rt = static_cast<RegionType>(b + 1);
                    std::string name = ShmProviderT::shm_name(heap_id_, k,
                        static_cast<int>(rt), s);

                    if (seg.state == SegmentEntry::State::LIVE) {
                        if (reinterpret_cast<const volatile uint32_t*>(&dir->descs[s].ready)[0] != 0) continue;

                        // ready==0: lender has detached (DETACHED on lender side).
                        if constexpr (ShmProviderT::is_single_node) {
                            // POSIX: shm_unlink is immediate, check if gone.
                            bool exists = ShmProviderT::shm_exists(name);
                            if (!exists) {
                                LOG_INFO("check_remote_segments: P" << k << " b=" << b
                                         << " s=" << s << " returned by owner (shm unlinked)");
                                if (seg.region.address && seg.region.size > 0) {
                                    ::munmap(seg.region.address, seg.region.size);
                                    seg.region.address = nullptr;
                                    seg.region.size = 0;
                                }
                                if (seg.handle != ShmProviderT::INVALID_HANDLE) {
                                    detach_with_refcount(k, rt, s, seg.handle);
                                    seg.handle = ShmProviderT::INVALID_HANDLE;
                                }
                                seg.state = SegmentEntry::State::RETURNED;
                            }
                        } else {
                            // UBSE: lender's shm_delete can't succeed while
                            // we're attached (1024 ATTACH_USING). We must
                            // detach our own import so the lender can delete.
                            // Transition: LIVE -> DETACHED (munmap + detach)
                            // Then on next check: DETACHED -> RETURNED
                            LOG_INFO("check_remote_segments: P" << k << " b=" << b
                                     << " s=" << s << " lender ready=0, detaching our import");
                            if (seg.region.address && seg.region.size > 0) {
                                ::munmap(seg.region.address, seg.region.size);
                                seg.region.address = nullptr;
                                seg.region.size = 0;
                            }
                            if (seg.handle != ShmProviderT::INVALID_HANDLE) {
                                detach_with_refcount(k, rt, s, seg.handle);
                                seg.handle = ShmProviderT::INVALID_HANDLE;
                            }
                            seg.state = SegmentEntry::State::DETACHED;
                            seg.detached_since_ns = steady_now_ns();
                        }
                    } else if (seg.state == SegmentEntry::State::DETACHED) {
                        // Check if lender has deleted the shm (after we
                        // released our import in the LIVE->DETACHED transition).
                        if constexpr (!ShmProviderT::is_single_node) {
                            bool exists = ShmProviderT::shm_exists(name);
                            if (!exists) {
                                LOG_INFO("check_remote_segments: P" << k << " b=" << b
                                         << " s=" << s << " returned (shm deleted by owner)");
                                seg.state = SegmentEntry::State::RETURNED;
                            }
                        }
                    }
                }
            }
        }
    }

    // -----------------------------------------------------------------------
    // Multi-proc/node refcount wrappers (§2c, §9a, §9b)
    // -----------------------------------------------------------------------
    //
    // These wrappers centralize the per-node, per-shm refcount logic so
    // the ~20 existing shm_close call sites don't need individual audits
    // (R6). The pattern is:
    //
    //   attach_with_refcount:  optimistic increment BEFORE shm_attach,
    //                          undo on attach failure (R1).
    //   create_with_refcount:  optimistic increment BEFORE shm_try_create,
    //                          undo on create failure (§9b, self-borrow).
    //   detach_with_refcount:  shm_close_fd + decrement + conditional
    //                          shm_detach_by_name (only when refcount==0).
    //
    // For POSIX (is_single_node=true), the refcount logic is skipped
    // entirely (R11) — the wrappers degenerate to plain attach/create/close.

    // Get pointer to the per-node refcount atomic for a given shm.
    // For METADATA: refcount is in BootstrapBlock.metadata_refcount[lender][*]
    // For DATA_*:   refcount is in BootstrapBlock.data_refcount[lender][bracket][seg][*]
    // Both are in the bootstrap block, which is always mapped — no dependency
    // on lender's metadata. This prevents the "null refcount ptr" issue when
    // attach_new_processes munmaps lender's metadata.
    std::atomic<uint16_t>* get_refcount_ptr(int lender_rank, int type,
                                             int seg_idx) {
        if (!bootstrap_block_) return nullptr;
        if (type == static_cast<int>(METADATA)) {
            return &bootstrap_block_->metadata_refcount[lender_rank][0];
        } else {
            int bracket = static_cast<int>(type) - 1;  // DATA_SMALL=1→0, DATA_LARGE=2→1
            size_t idx = ((static_cast<size_t>(lender_rank) * BootstrapBlock::DATA_REFCOUNT_BRACKETS + bracket)
                          * MAX_SEGMENTS + seg_idx) * MAX_PROCESSES;
            return &bootstrap_block_->data_refcount[idx];
        }
    }

    // attach_with_refcount — increments refcount BEFORE attach (R1, §9a)
    // Used by attach_and_map_remote_region and attach_data_segment.
    Result<ShmHandle> attach_with_refcount(int lender_rank, RegionType type,
                                            int seg_idx, bool cc = false) {
        std::string name = ShmProviderT::shm_name(heap_id_, lender_rank,
                                                   static_cast<int>(type), seg_idx);

        if constexpr (ShmProviderT::is_single_node) {
            // POSIX: no refcount, just attach
            return ShmProviderT::shm_attach(name, cc);
        }

        // UBSE: optimistic increment — reserve our slot in the refcount
        // BEFORE shm_attach. If a concurrent exiting process on the same
        // node decrements to 0 between our increment and our attach, it
        // will call shm_detach_by_name, releasing the node borrow. Our
        // subsequent shm_attach will get EXISTED (re-import) or succeed
        // freshly. The R1 race is closed: the increment is visible to
        // the decrementer before we attach.
        std::atomic<uint16_t>* refc = get_refcount_ptr(lender_rank, type, seg_idx);
#ifdef __aarch64__
        if (cc_mode_enabled().load(std::memory_order_relaxed)) {
            asm volatile("dc civac, %0" : : "r"(&refc[my_node_index_]) : "memory");
        }
            asm volatile("dsb sy" ::: "memory");
#endif
        uint16_t before = refc[my_node_index_].load(std::memory_order_acquire);
        refc[my_node_index_].fetch_add(1, std::memory_order_acq_rel);
#ifdef __aarch64__
        if (cc_mode_enabled().load(std::memory_order_relaxed)) {
            asm volatile("dc cvac, %0" : : "r"(&refc[my_node_index_]) : "memory");
            asm volatile("dsb sy" ::: "memory");
        }
#endif
        LOG_INFO("attach_with_refcount INC: name=" << name
                 << " lender=" << lender_rank << " type=" << static_cast<int>(type)
                 << " seg=" << seg_idx << " node=" << my_node_index_
                 << " before=" << before << " -> " << (before + 1)
                 << (cc ? " cc=yes" : " cc=no"));

        auto res = ShmProviderT::shm_attach(name, cc);
        if (is_err(res)) {
            // Attach failed — undo the optimistic increment
#ifdef __aarch64__
            if (cc_mode_enabled().load(std::memory_order_relaxed)) {
                asm volatile("dc civac, %0" : : "r"(&refc[my_node_index_]) : "memory");
            }
            asm volatile("dsb sy" ::: "memory");
#endif
            uint16_t prev = refc[my_node_index_]
                .fetch_sub(1, std::memory_order_acq_rel);
#ifdef __aarch64__
            if (cc_mode_enabled().load(std::memory_order_relaxed)) {
                asm volatile("dc cvac, %0" : : "r"(&refc[my_node_index_]) : "memory");
                asm volatile("dsb sy" ::: "memory");
            }
#endif
            if (prev == 1) {
                // We were the last refcount holder, but we never actually
                // attached. The borrow might have been released by a
                // concurrent detach. Try to release — NO_ATTACH is
                // harmless (shm_detach_by_name treats it as success).
                ShmProviderT::shm_detach_by_name(name);
            }
            return res;
        }
        return res;
    }

    // create_with_refcount — for lender's own shm (self-borrow path, §9b)
    // Used by create_and_map_own_region. The lender's own node gets a
    // self-map borrow from shm_create (obmm_import on lender's own node).
    // The self-map detach is a no-op at OBMM level, but the daemon's
    // import_desc_cnt is still decremented — so refcounting is MANDATORY
    // to prevent premature shm_delete completion.
    Result<ShmHandle> create_with_refcount(int lender_rank, RegionType type,
                                             int seg_idx, size_t effective_size,
                                             uint32_t provider_slot_id = 0,
                                             bool cc = false, bool* cc_effective = nullptr) {
        std::string name = ShmProviderT::shm_name(heap_id_, lender_rank,
                                                   static_cast<int>(type), seg_idx);

        if constexpr (ShmProviderT::is_single_node) {
            // POSIX: no refcount, just create (single-node provider rejects
            // non-zero provider_slot_id inside shm_try_create_on).
            return ShmProviderT::shm_try_create_on(name, effective_size, provider_slot_id, cc, cc_effective);
        }

        // UBSE: optimistic increment BEFORE shm_try_create. NOTE: the
        // refcount row is the CREATOR's node (my_node_index_) — the creator
        // imports the shm even when the provider is a remote node (it
        // attaches as a cross-node borrower of its own shm); the provider
        // node is the lender, not a borrower, so it holds no row here.
        std::atomic<uint16_t>* refc = get_refcount_ptr(lender_rank, type, seg_idx);
#ifdef __aarch64__
        if (cc_mode_enabled().load(std::memory_order_relaxed)) {
            asm volatile("dc civac, %0" : : "r"(&refc[my_node_index_]) : "memory");
        }
            asm volatile("dsb sy" ::: "memory");
#endif
        uint16_t before = refc[my_node_index_].load(std::memory_order_acquire);
        refc[my_node_index_].fetch_add(1, std::memory_order_acq_rel);
#ifdef __aarch64__
        if (cc_mode_enabled().load(std::memory_order_relaxed)) {
            asm volatile("dc cvac, %0" : : "r"(&refc[my_node_index_]) : "memory");
            asm volatile("dsb sy" ::: "memory");
        }
#endif
        LOG_INFO("create_with_refcount INC: name=" << name
                 << " lender=" << lender_rank << " type=" << static_cast<int>(type)
                 << " seg=" << seg_idx << " node=" << my_node_index_
                 << " before=" << before << " -> " << (before + 1)
                 << (cc ? " cc=yes" : " cc=no"));

        auto res = ShmProviderT::shm_try_create_on(name, effective_size, provider_slot_id, cc, cc_effective);
        if (is_err(res)) {
            // Create failed — undo the optimistic increment
#ifdef __aarch64__
            if (cc_mode_enabled().load(std::memory_order_relaxed)) {
                asm volatile("dc civac, %0" : : "r"(&refc[my_node_index_]) : "memory");
            }
            asm volatile("dsb sy" ::: "memory");
#endif
            uint16_t prev = refc[my_node_index_]
                .fetch_sub(1, std::memory_order_acq_rel);
#ifdef __aarch64__
            if (cc_mode_enabled().load(std::memory_order_relaxed)) {
                asm volatile("dc cvac, %0" : : "r"(&refc[my_node_index_]) : "memory");
                asm volatile("dsb sy" ::: "memory");
            }
#endif
            if (prev == 1) {
                // We were the last refcount holder, but we never actually
                // created/attached. Try to release — NO_ATTACH is harmless.
                // For self-map (lender's own node), this is a no-op at OBMM
                // level (MemShmUnImportExecutor skips self-map).
                ShmProviderT::shm_detach_by_name(name);
            }
            return res;
        }
        return res;
    }

    // Published registry shm helpers (million_type_id_registry.md §2.3).
    // Chunk 0 keeps the legacy single-shm name; chunks 1..N (large
    // registries split at the daemon's ~160 MB shm cap) get a -N suffix.
    std::string registry_shm_name(size_t chunk = 0) const {
        auto base = ShmProviderT::shm_registry_name(heap_id_);
        return chunk == 0 ? base : base + "-" + std::to_string(chunk);
    }

    Result<ShmHandle> shm_try_create_registry(const std::string& name, size_t size) {
        return ShmProviderT::shm_try_create_on(name, size, 0, config_.cc_default_);
    }

    Result<ShmHandle> shm_attach_registry(const std::string& name) {
        return ShmProviderT::shm_attach(name, config_.cc_default_);
    }

    int registry_handle_fd(ShmHandle h) {
        return ShmProviderT::shm_handle_fd(h);
    }

    void registry_close(ShmHandle h) {
        // Close the fd ONLY. Do NOT call the deprecated shm_close(), which
        // does an unconditional shm_detach_by_name() — that releases the
        // node-level borrow even while OTHER processes on the same node
        // still hold an attach to this heap-level registry shm. On UBSE
        // (multi-proc-per-node) a premature detach lets a subsequent
        // shm_unlink (test cleanup) delete the shm under a live mapping →
        // SIGBUS/SIGSEGV. The node borrow is released naturally as local
        // processes exit (the UBSE daemon defers shm deletion until all
        // borrows, local and remote, are gone), or via shm_unlink in the
        // heap teardown path. This mirrors the fd-close half of
        // detach_with_refcount; the registry is heap-level (not a
        // per-segment region) so it has no per-segment refcount slot and
        // the detach is intentionally deferred to process exit / heap unlink.
        ShmProviderT::shm_close_fd(h);
    }

    // Unlink (detach + delete) a published-registry shm by name. Used by the
    // heap teardown path (reset()): the registry is heap-level (ub-<heap>-
    // registry, no per-rank suffix), so it is NOT covered by unlink_node_shms
    // (UBSE) or cleanup_own_shms (POSIX), and P2#4's registry_close→shm_close_fd
    // removed the shm_detach_by_name that previously let the UBSE daemon
    // auto-clean the registry. Without an explicit unlink the registry shm
    // leaks across runs. The caller MUST munmap + close_fd the registry first
    // (UBSE shm_detach_by_name returns 1005 if an active mmap/fd remains).
    void registry_unlink(const std::string& name) {
        ShmProviderT::shm_unlink(name);
    }
    // Used by detach_all_regions, error paths in attach/create, and the
    // uffd-attached cleanup. The handle's fd is always closed; the
    // shm_detach_by_name is only called when refcount==0 (last on node).
    void detach_with_refcount(int lender_rank, RegionType type, int seg_idx,
                               ShmHandle& handle, bool do_detach = true) {
        ShmProviderT::shm_close_fd(handle);

        if constexpr (ShmProviderT::is_single_node) {
            return;  // POSIX: no detach needed
        }

        std::atomic<uint16_t>* refc = get_refcount_ptr(lender_rank, type, seg_idx);
        if (!refc) {
            LOG_WARN("detach_with_refcount: null refcount ptr for lender=" << lender_rank
                     << " type=" << static_cast<int>(type) << " seg=" << seg_idx);
            return;
        }
#ifdef __aarch64__
        if (cc_mode_enabled().load(std::memory_order_relaxed)) {
            asm volatile("dc civac, %0" : : "r"(&refc[my_node_index_]) : "memory");
        }
            asm volatile("dsb sy" ::: "memory");
#endif
        uint16_t prev = refc[my_node_index_]
            .fetch_sub(1, std::memory_order_acq_rel);
#ifdef __aarch64__
        if (cc_mode_enabled().load(std::memory_order_relaxed)) {
            asm volatile("dc cvac, %0" : : "r"(&refc[my_node_index_]) : "memory");
            asm volatile("dsb sy" ::: "memory");
        }
#endif
        std::string name = ShmProviderT::shm_name(heap_id_, lender_rank,
                                                   static_cast<int>(type), seg_idx);
        LOG_INFO("detach_with_refcount: name=" << name
                 << " my_node_index=" << my_node_index_
                 << " prev=" << prev << " do_detach=" << do_detach);
        if (do_detach && prev == 1) {
            // Last process on this node — release the node-level borrow
            ShmProviderT::shm_detach_by_name(name);
        } else if (do_detach && prev != 1) {
            LOG_WARN("detach_with_refcount: refcount was " << prev
                     << " (expected 1), NOT detaching " << name);
        }
    }

    Result<Region> create_and_map_own_region(RegionType type, size_t size, void* fixed_va,
                                                 int segment_idx = 0, ShmHandle* out_handle = nullptr,
                                                 uint32_t provider_slot_id = 0,
                                                 bool cc = false, bool* cc_effective = nullptr) {
        size_t effective_size = round_up_shm_size(size);
        std::string name = ShmProviderT::shm_name(heap_id_, rank_, static_cast<int>(type), segment_idx);
        LOG_INFO("create_own_region: name=" << name << " logical=" << size << " effective=" << effective_size << " VA=" << fixed_va
                 << " provider_slot=" << provider_slot_id);
        // §9b: Use create_with_refcount (optimistic increment BEFORE
        // shm_try_create). The lender's own node gets a self-map borrow
        // from shm_create (obmm_import on lender's own node). The
        // self-map detach is a no-op at OBMM level, but the daemon's
        // import_desc_cnt is still decremented — so refcounting is
        // MANDATORY to prevent premature shm_delete completion.
        auto handle_res = create_with_refcount(rank_, type, segment_idx, effective_size, provider_slot_id, cc, cc_effective);
        if (is_err(handle_res)) {
            auto err = unwrap_err(handle_res);
            if (err.kind == ErrorKind::ShmExists) {
                LOG_WARN("create_own_region: shm " << name << " already exists (stale from dead process?), unlinking and retrying");
                ShmProviderT::shm_unlink(name);
                // Retry with create_with_refcount (the optimistic increment
                // was already undone inside the previous create_with_refcount
                // failure path).
                handle_res = create_with_refcount(rank_, type, segment_idx, effective_size, provider_slot_id, cc, cc_effective);
                if (is_err(handle_res)) {
                    auto err2 = unwrap_err(handle_res);
                    if (err2.kind == ErrorKind::ShmExists) {
                        // shm_delete failed (1024 — daemon still has the
                        // stale shm attached). Fall back to attaching the
                        // existing shm. P0 will reinitialize the metadata
                        // region, overwriting the stale data. This is safe
                        // because the VA layout (sizes, offsets) is
                        // determined by compile-time constants — same
                        // heap_id → same layout.
                        LOG_WARN("create_own_region: can't delete stale shm "
                                 << name << " (1024), falling back to attach");
                        handle_res = attach_with_refcount(rank_, type, segment_idx, cc);
                    }
                }
            }
            if (is_err(handle_res)) {
                return unwrap_err(handle_res);
            }
        }
        ShmHandle handle = unwrap(handle_res);

        uintptr_t va = reinterpret_cast<uintptr_t>(fixed_va);
        // Register with fault handler before mmap (covers the race window
        // between fd-open and mmap for own-segment creation).
        fh_register_segment(va, effective_size,
                            ShmProviderT::shm_handle_fd(handle),
                            /*already_attached=*/false);

        int flags = MAP_SHARED | (va_reserved_ ? MAP_FIXED : MAP_FIXED_NOREPLACE);
        if (detect_overcommit() && type >= DATA_SMALL) {
            flags |= MAP_NORESERVE;
        }

        void* ptr = ::mmap(fixed_va, effective_size, PROT_READ | PROT_WRITE, flags, ShmProviderT::shm_handle_fd(handle), 0);
        if (ptr == MAP_FAILED) {
            LOG_WARN("mmap MAP_FIXED_NOREPLACE failed for " << name
                      << " at VA " << fixed_va << ": " << strerror(errno));
            // §9b: detach_with_refcount (NOT shm_close) + shm_unlink on
            // mmap failure. The refcount was incremented in
            // create_with_refcount; detach_with_refcount decrements and
            // only calls shm_detach_by_name when refcount==0.
            detach_with_refcount(rank_, type, segment_idx, handle);
            ShmProviderT::shm_unlink(name);
            return Error(ErrorKind::Mmap, std::error_code(errno, std::system_category()));
        }

        fh_mark_attached(va);

        LOG_TRACE("create_own_region ok: name=" << name << " addr=" << ptr << " size=" << effective_size);

        if (out_handle) {
            *out_handle = handle;
        } else {
            // §9b: shm_close_fd only — refcount stays at 1, decremented
            // in detach_all_regions when the process exits.
            ShmProviderT::shm_close_fd(handle);
        }

        Region region;
        region.id = RegionId(name);
        region.address = ptr;
        region.size = effective_size;
        region.capacity = effective_size;
        region.created = true;
        return region;
    }

    Result<Region> attach_and_map_remote_region(int remote_pid, RegionType type,
                                                     size_t expected_size, void* fixed_va,
                                                     int segment_idx = 0, ShmHandle* out_handle = nullptr,
                                                     bool cc = false) {
        size_t effective_size = round_up_shm_size(expected_size);
        std::string name = ShmProviderT::shm_name(heap_id_, remote_pid, static_cast<int>(type), segment_idx);
        LOG_INFO("attach_remote_region: name=" << name << " expected=" << expected_size << " effective=" << effective_size << " VA=" << fixed_va
                 << (cc ? " cc=yes" : " cc=no"));
        // §9a: Use attach_with_refcount (optimistic increment BEFORE attach).
        // On mmap failure below, detach_with_refcount decrements and
        // conditionally calls shm_detach_by_name (only when refcount==0).
        auto handle_res = attach_with_refcount(remote_pid, type, segment_idx, cc);
        if (is_err(handle_res)) {
            return unwrap_err(handle_res);
        }
        ShmHandle handle = unwrap(handle_res);

        uintptr_t va = reinterpret_cast<uintptr_t>(fixed_va);
        // Register with fault handler before mmap (covers the race window
        // between fd-open and mmap for remote-segment attach).
        fh_register_segment(va, effective_size,
                            ShmProviderT::shm_handle_fd(handle),
                            /*already_attached=*/false);

        int flags = MAP_SHARED | (va_reserved_ ? MAP_FIXED : MAP_FIXED_NOREPLACE);
        if (detect_overcommit() && type >= DATA_SMALL) {
            flags |= MAP_NORESERVE;
        }

        void* ptr = ::mmap(fixed_va, effective_size, PROT_READ | PROT_WRITE, flags, ShmProviderT::shm_handle_fd(handle), 0);
        if (ptr == MAP_FAILED) {
            LOG_WARN("mmap MAP_FIXED_NOREPLACE attach failed for " << name
                      << " at VA " << fixed_va << ": " << strerror(errno));
            // §9a: detach_with_refcount (NOT shm_close) on mmap failure.
            detach_with_refcount(remote_pid, type, segment_idx, handle);
            return Error(ErrorKind::Mmap, std::error_code(errno, std::system_category()));
        }

        fh_mark_attached(va);

        LOG_TRACE("attach_remote_region ok: name=" << name << " addr=" << ptr << " size=" << effective_size);

        if (out_handle) {
            *out_handle = handle;
        } else {
            // R6: Use shm_close_fd (not shm_close) to avoid premature detach.
            // The refcount is still 1 (incremented in attach_with_refcount).
            // It will be decremented in detach_all_regions when the process exits.
            ShmProviderT::shm_close_fd(handle);
        }

        Region region;
        region.id = RegionId(name);
        region.address = ptr;
        region.size = effective_size;
        region.capacity = effective_size;
        region.created = false;
        return region;
    }

    static bool detect_overcommit() {
        int fd = ::open("/proc/sys/vm/overcommit_memory", O_RDONLY);
        if (fd >= 0) {
            char buf[32];
            ssize_t n = ::read(fd, buf, sizeof(buf));
            ::close(fd);
            if (n >= 1) {
                return (buf[0] == '0' || buf[0] == '1');
            }
        }
        return true;
    }

    Result<bool> create_own_regions(size_t metadata_size,
                                     size_t data_small_slabs,
                                     size_t data_large_slabs,
                                     size_t data_huge_slots) {
        LOG_INFO("create_own_regions: pid=" << rank_ << " metadata=" << metadata_size
                 << " small_slabs=" << data_small_slabs << " large_slabs=" << data_large_slabs
                 << " huge_slots=" << data_huge_slots);

        if (rank_ == 0) {
            auto res = create_and_map_own_region(METADATA, metadata_size,
                reinterpret_cast<void*>(va_layout_.metadata_va[0]), 0, &metadata_handles_[0],
                0, config_.cc_default_);
            if (is_err(res)) return unwrap_err(res);
            metadata_regions_[0] = unwrap(res);
        }

        size_t slab_counts[] = {data_small_slabs, data_large_slabs, data_huge_slots};
        RegionType types[] = {DATA_SMALL, DATA_LARGE, DATA_HUGE};
        uintptr_t base_vas[] = {
            va_layout_.data_small_va[rank_],
            va_layout_.data_large_va[rank_],
            va_layout_.data_huge_va[rank_]
        };

        for (int b = 0; b < DATA_BRACKETS; ++b) {
            if (slab_counts[b] == 0) continue;

            size_t seg_size;
            if (b < 2) {
                if (b == 0) {
                    auto sl = SegmentLayout<Small>::compute(slab_counts[b]);
                    seg_size = sl.total_size;
                } else {
                    auto sl = SegmentLayout<Large>::compute(slab_counts[b]);
                    seg_size = sl.total_size;
                }
            } else {
                seg_size = HUGE_SLOTS_PER_SEGMENT * HugeSize::SLAB_SIZE;
            }

            SegmentEntry entry;
            auto res = create_and_map_own_region(types[b], seg_size,
                reinterpret_cast<void*>(base_vas[b]), 0, &entry.handle);
            if (is_err(res)) return unwrap_err(res);
            entry.region = unwrap(res);
            segments_[rank_][b].push_back(std::move(entry));
        }

        if (rank_ != 0) {
            auto res = create_and_map_own_region(METADATA, metadata_size,
                reinterpret_cast<void*>(va_layout_.metadata_va[rank_]), 0, &metadata_handles_[rank_],
                0, config_.cc_default_);
            if (is_err(res)) return unwrap_err(res);
            metadata_regions_[rank_] = unwrap(res);
        }

        own_created_ = true;
        is_owner_for_process_[rank_] = true;
        LOG_INFO("create_own_regions complete: pid=" << rank_);
        return true;
    }

    bool wait_for_all_shms(int timeout_ms = 30000) {
        int total_expected = 0;
        for (int k = 0; k < total_processes_; ++k) {
            total_expected++;
            if (config_.slab_count_small[k] > 0) total_expected++;
            if (config_.slab_count_large[k] > 0) total_expected++;
            if (config_.huge_slots[k] > 0) total_expected++;
        }
        LOG_INFO("wait_for_all_shms: expected=" << total_expected << " timeout=" << timeout_ms << "ms");

        int check_interval_ms = 100;
        int elapsed = 0;

        while (elapsed < timeout_ms) {
            int found = 0;
            for (int k = 0; k < total_processes_; ++k) {
                std::string name = ShmProviderT::shm_name(heap_id_, k, METADATA, 0);
                if (ShmProviderT::shm_exists(name)) found++;

                if (config_.slab_count_small[k] > 0) {
                    name = ShmProviderT::shm_name(heap_id_, k, DATA_SMALL, 0);
                    if (ShmProviderT::shm_exists(name)) found++;
                }
                if (config_.slab_count_large[k] > 0) {
                    name = ShmProviderT::shm_name(heap_id_, k, DATA_LARGE, 0);
                    if (ShmProviderT::shm_exists(name)) found++;
                }
                if (config_.huge_slots[k] > 0) {
                    name = ShmProviderT::shm_name(heap_id_, k, DATA_HUGE, 0);
                    if (ShmProviderT::shm_exists(name)) found++;
                }
            }
            if (found >= total_expected) {
                LOG_INFO("wait_for_all_shms: found " << found << "/" << total_expected << " after " << elapsed << "ms");
                return true;
            }
            LOG_TRACE("wait_for_all_shms: found " << found << "/" << total_expected << " elapsed=" << elapsed << "ms");
            ::usleep(check_interval_ms * 1000);
            elapsed += check_interval_ms;
        }

        LOG_WARN("Timeout waiting for all shm objects");
        return false;
    }

    Result<bool> attach_all_remote_regions() {
        LOG_INFO("attach_all_remote_regions: pid=" << rank_ << " total=" << total_processes_);
        for (int k = 0; k < total_processes_; ++k) {
            if (k == rank_) continue;

            is_owner_for_process_[k] = false;

            typename DistributedShmBackend<ShmProviderT>::SharedRegionLayout remote_sl = compute_distributed_shared_region_layout<DistributedAllocatorShared>(
                k, total_processes_, config_.huge_slots[k],
                config_.slab_count_small[k], config_.slab_count_large[k]);

            LOG_INFO("attach_remote: k=" << k << " metadata_size=" << remote_sl.total_size);

            auto res = attach_and_map_remote_region(k, METADATA, remote_sl.total_size,
                reinterpret_cast<void*>(va_layout_.metadata_va[k]), 0, &metadata_handles_[k],
                config_.cc_default_);
            if (is_err(res)) return unwrap_err(res);
            metadata_regions_[k] = unwrap(res);

            if (config_.slab_count_small[k] > 0) {
                auto sl = SegmentLayout<Small>::compute(config_.slab_count_small[k]);
                size_t seg_size = std::max(sl.total_size, static_cast<size_t>(ShmProviderT::min_shm_size));
                // AR-24: match the lender's recorded coherence contract.
                bool cc = segment_is_cc(k, 0, 0);
                SegmentEntry entry;
                res = attach_and_map_remote_region(k, DATA_SMALL, seg_size,
                    reinterpret_cast<void*>(va_layout_.data_small_va[k]), 0, &entry.handle, cc);
                if (is_err(res)) return unwrap_err(res);
                entry.region = unwrap(res);
                segments_[k][0].push_back(std::move(entry));
            }

            if (config_.slab_count_large[k] > 0) {
                auto sl = SegmentLayout<Large>::compute(config_.slab_count_large[k]);
                size_t seg_size = std::max(sl.total_size, static_cast<size_t>(ShmProviderT::min_shm_size));
                bool cc = segment_is_cc(k, 1, 0);
                SegmentEntry entry;
                res = attach_and_map_remote_region(k, DATA_LARGE, seg_size,
                    reinterpret_cast<void*>(va_layout_.data_large_va[k]), 0, &entry.handle, cc);
                if (is_err(res)) return unwrap_err(res);
                entry.region = unwrap(res);
                segments_[k][1].push_back(std::move(entry));
            }

            if (config_.huge_slots[k] > 0) {
                size_t remote_data_huge_size = config_.huge_slots[k] * HugeSize::SLAB_SIZE;
                bool cc = segment_is_cc(k, 2, 0);
                SegmentEntry entry;
                res = attach_and_map_remote_region(k, DATA_HUGE, remote_data_huge_size,
                    reinterpret_cast<void*>(va_layout_.data_huge_va[k]), 0, &entry.handle, cc);
                if (is_err(res)) return unwrap_err(res);
                entry.region = unwrap(res);
                segments_[k][2].push_back(std::move(entry));
            }
        }

        all_attached_ = true;
        return true;
    }

    // Collect shm names for all ranks on this node, by reading the
    // segment directories from each rank's metadata (if still mapped)
    // and from segments_ (which tracks segments we attached/created).
    // Must be called BEFORE detach_all_regions (which munmaps everything).
    void collect_node_shm_names() {
        node_shm_names_.clear();
        if (!bootstrap_block_) return;

        uint32_t local_slot = local_node_slot_id_;
        for (int k = 0; k < static_cast<int>(MAX_PROCESSES); ++k) {
            // Check if this rank is on our node
            uint32_t slot_node = bootstrap_block_->slots[k].node_slot_id
                .load(std::memory_order_acquire);
            if (slot_node != local_slot && local_slot != 0) {
                // Also include our own rank even if node_slot_id
                // wasn't set yet (edge case)
                if (k != rank_) continue;
            }

            // Metadata name (always one per rank)
            node_shm_names_.push_back(
                ShmProviderT::shm_name(heap_id_, k, METADATA, 0));

            // Data segments: read from segment directory if mapped,
            // otherwise fall back to segments_ entries.
            for (int b = 0; b < DATA_BRACKETS; ++b) {
                SegmentDirectory* dir = segment_directory(k, b);
                if (dir) {
                    // Read from segment directory — has ALL segments
                    // for this rank, not just the ones we attached.
                    // Collect by name (not ready flag): a DETACHED segment
                    // (reclaim decay1 fired) has ready==0 but the shm still
                    // exists in the daemon and must be unlinked. Skipping
                    // it here would miss it in unlink_node_shms → shm_unlink
                    // fails (1005 active mmap).
                    for (size_t s = 0; s < MAX_SEGMENTS; ++s) {
                        if (dir->descs[s].name[0] != '\0') {
                            node_shm_names_.push_back(dir->descs[s].name);
                        }
                    }
                } else {
                    // Metadata not mapped — fall back to segments_
                    for (auto& seg : segments_[k][b]) {
                        if (seg.handle != ShmProviderT::INVALID_HANDLE) {
                            node_shm_names_.push_back(
                                ShmProviderT::shm_name(heap_id_, k,
                                    static_cast<RegionType>(b + 1),
                                    static_cast<int>(
                                        &seg - segments_[k][b].data())));
                        }
                    }
                }
            }
        }

        LOG_INFO("collect_node_shm_names: collected " << node_shm_names_.size()
                 << " shm names for cleanup");
    }

    void detach_all_regions() {
        if constexpr (ShmProviderT::has_reliable_unreferenced_check) {
            // When am_last_on_node, skip detaching OWN regions —
            // unlink_node_shms will detach+delete them via shm_unlink
            // (which needs the self-map borrow active to race the
            // daemon's delete window). When NOT last, detach all
            // (including own) since unlink_node_shms won't run.
            bool skip_own = false;
            if (bootstrap_block_ && my_node_index_ < MAX_PROCESSES) {
                skip_own = (bootstrap_block_->node_proc_count[my_node_index_]
                            .load(std::memory_order_acquire) == 0);
            }
            LOG_INFO("detach_all_regions: pid=" << rank_
                     << " skip_own=" << skip_own);
            // Remote regions (k != rank_): metadata + data segments.
            // Use detach_with_refcount (§2c, §9a): close fd + decrement
            // refcount + conditional shm_detach_by_name (only when
            // refcount==0, i.e., last process on this node for this shm).
            for (int k = 0; k < total_processes_; ++k) {
                if (k == rank_) continue;
                for (int b = 0; b < DATA_BRACKETS; ++b) {
                    int seg_idx = 0;
                    for (auto& seg : segments_[k][b]) {
                        if (seg.region.address && seg.region.size > 0) {
                            ::munmap(seg.region.address, seg.region.size);
                            seg.region.address = nullptr;
                            seg.region.size = 0;
                        }
                        if (seg.handle != ShmProviderT::INVALID_HANDLE) {
                            detach_with_refcount(k, static_cast<RegionType>(b + 1),
                                                 seg_idx, seg.handle);
                            seg.handle = ShmProviderT::INVALID_HANDLE;
                        }
                        ++seg_idx;
                    }
                }
                if (metadata_regions_[k].address && metadata_regions_[k].size > 0) {
                    ::munmap(metadata_regions_[k].address, metadata_regions_[k].size);
                    metadata_regions_[k].address = nullptr;
                    metadata_regions_[k].size = 0;
                }
                if (metadata_handles_[k] != ShmProviderT::INVALID_HANDLE) {
                    detach_with_refcount(k, METADATA, 0, metadata_handles_[k]);
                    metadata_handles_[k] = ShmProviderT::INVALID_HANDLE;
                }
            }
            // Own regions (k == rank_): always munmap + close fd +
            // decrement refcount. Skip the shm_detach_by_name when
            // am_last_on_node (unlink_node_shms will detach+delete
            // via shm_unlink, which needs the borrow active to race
            // the daemon's delete window).
            for (int b = 0; b < DATA_BRACKETS; ++b) {
                int seg_idx = 0;
                for (auto& seg : segments_[rank_][b]) {
                    if (seg.region.address && seg.region.size > 0) {
                        ::munmap(seg.region.address, seg.region.size);
                        seg.region.address = nullptr;
                    }
                    if (seg.handle != ShmProviderT::INVALID_HANDLE) {
                        detach_with_refcount(rank_, static_cast<RegionType>(b + 1),
                                             seg_idx, seg.handle, !skip_own);
                        seg.handle = ShmProviderT::INVALID_HANDLE;
                    }
                    ++seg_idx;
                }
            }
            if (metadata_regions_[rank_].address && metadata_regions_[rank_].size > 0) {
                ::munmap(metadata_regions_[rank_].address, metadata_regions_[rank_].size);
                metadata_regions_[rank_].address = nullptr;
            }
            if (metadata_handles_[rank_] != ShmProviderT::INVALID_HANDLE) {
                detach_with_refcount(rank_, METADATA, 0, metadata_handles_[rank_], !skip_own);
                metadata_handles_[rank_] = ShmProviderT::INVALID_HANDLE;
            }

            // Detach segments that were attached on-demand by the uffd
            // handler. These are NOT in segments_[k][b] (the uffd handler
            // avoids touching that vector to prevent data races). They are
            // tracked in g_uffd_attached. The handler thread is already
            // stopped (uffd_uninstall ran earlier in the destructor), so
            // no race on the vector — but we lock anyway for safety.
            //
            // The uffd handler calls ShmProviderT::shm_attach directly
            // (NOT attach_with_refcount), so the refcount was never
            // incremented. We munmap + shm_close_fd here. The node-level
            // borrow is released later by detach_uffd_attached() — only
            // when this is the last process on the node (am_last_on_node).
            // This avoids prematurely releasing the borrow when other
            // processes on the same node still have active mappings.
            {
                std::lock_guard<std::mutex> lk(g_uffd_attached_mtx);
                for (auto& e : g_uffd_attached) {
                    if (e.addr) {
                        ::munmap(e.addr, e.size);
                    }
                    if (e.size > 0) {
                        ShmHandle h;
                        std::memcpy(&h, e.handle_buf, sizeof(ShmHandle));
                        if (h != ShmProviderT::INVALID_HANDLE) {
                            ShmProviderT::shm_close_fd(h);
                        }
                    }
                }
                // DON'T clear g_uffd_attached — detach_uffd_attached()
                // needs the names to call shm_detach_by_name.
                LOG_INFO("detach_all_regions: uffd-attached segments munmapped+fd-closed");
            }
        }
    }

    // Release node-level borrows for uffd-attached segments. Called
    // ONLY when am_last_on_node (last process on this node). Iterates
    // g_uffd_attached and calls shm_detach_by_name for each segment's
    // shm name. Without this, cross-node borrows established by the
    // uffd handler are never released, causing the peer process to
    // hang in wait_for_unreferenced().
    void detach_uffd_attached() {
        if constexpr (ShmProviderT::has_reliable_unreferenced_check) {
            std::lock_guard<std::mutex> lk(g_uffd_attached_mtx);
            for (auto& e : g_uffd_attached) {
                if (e.size > 0) {
                    ShmHandle h;
                    std::memcpy(&h, e.handle_buf, sizeof(ShmHandle));
                    if (h != ShmProviderT::INVALID_HANDLE) {
                        std::string name(h.name);
                        ShmProviderT::shm_detach_by_name(name);
                    }
                }
            }
            g_uffd_attached.clear();
            LOG_INFO("detach_uffd_attached: node-level borrows released");
        } else {
            // POSIX: no node-level borrow to release. Just clear the vector.
            std::lock_guard<std::mutex> lk(g_uffd_attached_mtx);
            g_uffd_attached.clear();
        }
    }

    // Clear uffd-attached tracking without releasing node-level borrows.
    // Used when NOT am_last_on_node (the last process on this node will
    // call detach_uffd_attached to release the borrows).
    void clear_uffd_attached() {
        std::lock_guard<std::mutex> lk(g_uffd_attached_mtx);
        g_uffd_attached.clear();
    }

    // Returns true if every non-self rank with a
    // claimed slot has a stale heartbeat (or no heartbeat at all). Used
    // by wait_for_unreferenced to decide whether the daemon's
    // "still referenced" report is from a live borrower (keep waiting)
    // or a dead borrower (proceed — it will never release).
    bool all_peers_dead_or_silent(uint64_t now_ns) {
        if (!bootstrap_block_) return false;
        for (int k = 0; k < static_cast<int>(MAX_PROCESSES); ++k) {
            if (k == rank_) continue;
            int32_t pid = bootstrap_block_->slots[k].pid.load(
                std::memory_order_acquire);
            if (pid == 0) continue;  // empty slot — not a peer
            uint64_t seq = bootstrap_block_->slots[k].heartbeat_seq.load(
                std::memory_order_acquire);
            if (seq == 0) {
                // Peer hasn't published a heartbeat. This happens when
                // heartbeat is disabled (UBALLOC_HEARTBEAT_ENABLED=0)
                // or the peer just joined but hasn't written yet.
                //
                // Fall back to kill(pid,0) ONLY for same-node peers.
                // kill(pid,0) is reliable for same-node processes but
                // returns ESRCH for ALL cross-node PIDs (alive or dead)
                // — using it on cross-node peers would falsely declare
                // them dead. Distinguish via node_index: if the peer's
                // node_index differs from ours, we cannot kill-check it
                // and must conservatively treat it as alive (return false).
                uint32_t peer_node_idx = bootstrap_block_->slots[k].node_index
                    .load(std::memory_order_acquire);
                bool same_node = (peer_node_idx == my_node_index_);
                if constexpr (ShmProviderT::is_single_node) {
                    same_node = true;  // POSIX: all processes are same-node
                }
                if (same_node && pid != 0 &&
                    pid != static_cast<int32_t>(::getpid())) {
                    if (::kill(pid, 0) == -1 && errno == ESRCH) {
                        // Same-node peer process is dead — skip it.
                        continue;
                    }
                }
                // Cross-node peer or kill says alive — conservatively
                // treat as alive (keep waiting).
                return false;
            }
            if (seq != last_seen_heartbeat_seq_[k].load(std::memory_order_relaxed)) {
                // Counter advanced — peer is alive
                last_seen_heartbeat_seq_[k].store(seq, std::memory_order_relaxed);
                last_heartbeat_change_ns_[k].store(now_ns, std::memory_order_relaxed);
                return false;
            }
            // Counter unchanged — check if stagnant beyond timeout
            uint64_t last_change = last_heartbeat_change_ns_[k].load(std::memory_order_relaxed);
            if (last_change == 0) {
                // First observation — record and give grace
                last_seen_heartbeat_seq_[k].store(seq, std::memory_order_relaxed);
                last_heartbeat_change_ns_[k].store(now_ns, std::memory_order_relaxed);
                return false;
            }
            if ((now_ns - last_change) <= dead_peer_timeout_ns_) return false;
        }
        return true;  // no fresh-heartbeat peer found
    }

    void wait_for_unreferenced() {
        if constexpr (ShmProviderT::has_reliable_unreferenced_check) {
            // Per-poll, check the heartbeat of every peer rank. If all peer
			// slots have stale heartbeats, any "still referenced" report from
			// the daemon is from a dead borrower that will never release —
			// proceed past (the residue — orphaned import + lingering
			// shm name + physical memory — is handled by the daemon's GC and
			// the external cleanup_shms_ub.sh script). A hard
            // timeout (UBALLOC_WAIT_UNREFERENCED_TIMEOUT_MS, default 0
            // = disabled) provides a backstop independent of heartbeats.
            auto wait_one = [&](const std::string& name) {
                uint64_t deadline_ns = 0;
                if (wait_unreferenced_timeout_ms_ > 0) {
                    deadline_ns = steady_now_ns() +
                        static_cast<uint64_t>(wait_unreferenced_timeout_ms_) * 1'000'000ULL;
                }
                while (true) {
                    if (ShmProviderT::shm_is_unreferenced(name)) return;
                    uint64_t now = steady_now_ns();
                    if (all_peers_dead_or_silent(now)) {
                        LOG_WARN("wait_for_unreferenced: " << name
                                 << " still referenced but all peers dead/silent — proceeding");
                        return;
                    }
                    if (deadline_ns != 0 && now >= deadline_ns) {
                        LOG_WARN("wait_for_unreferenced: " << name
                                 << " hard timeout " << wait_unreferenced_timeout_ms_
                                 << "ms reached — proceeding");
                        return;
                    }
                    ::usleep(1000);
                }
            };
            // Own metadata + data segments
            std::string name = ShmProviderT::shm_name(heap_id_, rank_, METADATA, 0);
            wait_one(name);
            for (int b = 0; b < DATA_BRACKETS; ++b) {
                for (size_t s = 0; s < segments_[rank_][b].size(); ++s) {
                    name = ShmProviderT::shm_name(heap_id_, rank_, static_cast<RegionType>(b + 1), static_cast<int>(s));
                    wait_one(name);
                }
            }
            // Bootstrap shm: only the owner (rank 0) waits.
            // Non-owners (rank > 0) just release their own borrow
            // (in release_bootstrap_borrow, before this call) and
            // exit — they don't delete the bootstrap and have no
            // need to wait for other processes' borrows.
            // The owner waits to ensure all other nodes released
            // their borrows before the bootstrap is cleaned up.
            // Without this, a non-owner hangs if another process
            // (e.g., a consumer stuck in lookup_by_type_blocking)
            // still holds a bootstrap borrow.
            if (rank_ == 0) {
                name = ShmProviderT::bootstrap_shm_name(heap_id_);
                wait_one(name);
            }
        }
    }

    void unlink_own_shms() {
        if constexpr (ShmProviderT::has_reliable_unreferenced_check) {
            if (is_owner_for_process_[rank_]) {
                std::string name = ShmProviderT::shm_name(heap_id_, rank_, METADATA, 0);
                ShmProviderT::shm_unlink(name);
                for (int b = 0; b < DATA_BRACKETS; ++b) {
                    for (size_t s = 0; s < segments_[rank_][b].size(); ++s) {
                        name = ShmProviderT::shm_name(heap_id_, rank_, static_cast<RegionType>(b + 1), static_cast<int>(s));
                        ShmProviderT::shm_unlink(name);
                    }
                }
            }
        }
    }

    // §5d: unlink_node_shms — delete ALL shms created by ANY rank on this
    // node. Called by the destructor when am_last_on_node (§5c). Scans
    // bootstrap slots to find all ranks on this node, then constructs shm
    // names directly (shm_list_with_prefix returns empty after the local
    // node's borrows are released by detach_all_regions). Also detaches +
    // deletes the bootstrap shm (its borrow is released in
    // cleanup_bootstrap_mapping, which runs AFTER this — so we must detach
    // it here before deleting).
    void unlink_node_shms() {
        if constexpr (ShmProviderT::has_reliable_unreferenced_check) {
            // Use collected names (from collect_node_shm_names, called
            // before detach_all_regions). Falls back to blind guess
            // if collection wasn't done (node_shm_names_ empty).
            if (!node_shm_names_.empty()) {
                for (const auto& name : node_shm_names_) {
                    LOG_INFO("unlink_node_shms: deleting " << name);
                    ShmProviderT::shm_unlink(name);
                }
            } else {
                // Fallback: blind-guess metadata + 48 data segment
                // indices per rank on this node.
                uint32_t local_slot = local_node_slot_id_;
                for (int k = 0; k < static_cast<int>(MAX_PROCESSES); ++k) {
                    uint32_t slot_node = bootstrap_block_->slots[k].node_slot_id
                        .load(std::memory_order_acquire);
                    if (slot_node != local_slot && local_slot != 0) {
                        if (k != rank_) continue;
                    }
                    ShmProviderT::shm_unlink(
                        ShmProviderT::shm_name(heap_id_, k, METADATA, 0));
                    for (int b = 0; b < 3; ++b) {
                        for (int s = 0; s < 16; ++s) {
                            ShmProviderT::shm_unlink(
                                ShmProviderT::shm_name(heap_id_, k,
                                    static_cast<RegionType>(b + 1), s));
                        }
                    }
                }
            }

            // Bootstrap shm: munmap + close fd first (UBSE returns
            // 1005 if shm_detach is called while there's an active
            // mmap or open device fd), then shm_unlink (which
            // detaches + retries delete).
            if (bootstrap_ptr_) {
                size_t bs_mmap_size = round_up_shm_size(BOOTSTRAP_SIZE);
                ::munmap(bootstrap_ptr_, bs_mmap_size);
                bootstrap_ptr_ = nullptr;
                bootstrap_block_ = nullptr;
            }
            if (bootstrap_handle_ != ShmProviderT::INVALID_HANDLE) {
                ShmProviderT::shm_close_fd(bootstrap_handle_);
                bootstrap_handle_ = ShmProviderT::INVALID_HANDLE;
            }
            std::string bs_name = ShmProviderT::bootstrap_shm_name(heap_id_);
            ShmProviderT::shm_unlink(bs_name);
        }
    }

    void cleanup_remote_regions() {
        if constexpr (!ShmProviderT::has_reliable_unreferenced_check) {
            LOG_INFO("cleanup_remote_regions: pid=" << rank_);
            for (int k = 0; k < total_processes_; ++k) {
                if (k == rank_) continue;
                for (int b = 0; b < DATA_BRACKETS; ++b) {
                    for (auto& seg : segments_[k][b]) {
                        if (seg.region.address && seg.region.size > 0) {
                            ::munmap(seg.region.address, seg.region.size);
                            seg.region.address = nullptr;
                            seg.region.size = 0;
                        }
                        if (seg.handle != ShmProviderT::INVALID_HANDLE) {
                            ShmProviderT::shm_close(seg.handle);
                            seg.handle = ShmProviderT::INVALID_HANDLE;
                        }
                    }
                }
                if (metadata_regions_[k].address && metadata_regions_[k].size > 0) {
                    ::munmap(metadata_regions_[k].address, metadata_regions_[k].size);
                    metadata_regions_[k].address = nullptr;
                    metadata_regions_[k].size = 0;
                }
                if (metadata_handles_[k] != ShmProviderT::INVALID_HANDLE) {
                    ShmProviderT::shm_close(metadata_handles_[k]);
                    metadata_handles_[k] = ShmProviderT::INVALID_HANDLE;
                }
            }
        }
    }

    void cleanup_own_shms() {
        if constexpr (!ShmProviderT::has_reliable_unreferenced_check) {
            LOG_INFO("cleanup_own_shms: pid=" << rank_);
            for (int b = 0; b < DATA_BRACKETS; ++b) {
                RegionType rt = static_cast<RegionType>(b + 1);
                for (size_t s = 0; s < segments_[rank_][b].size(); ++s) {
                    std::string name = ShmProviderT::shm_name(heap_id_, rank_, rt, static_cast<int>(s));
                    auto& seg = segments_[rank_][b][s];
                    if (seg.region.address && seg.region.size > 0) {
                        ::munmap(seg.region.address, seg.region.size);
                        seg.region.address = nullptr;
                    }
                    if (seg.handle != ShmProviderT::INVALID_HANDLE) {
                        ShmProviderT::shm_close(seg.handle);
                        seg.handle = ShmProviderT::INVALID_HANDLE;
                    }
                    if (is_owner_for_process_[rank_]) {
                        ShmProviderT::shm_unlink(name);
                    }
                }
            }
            std::string mname = ShmProviderT::shm_name(heap_id_, rank_, METADATA, 0);
            if (metadata_regions_[rank_].address && metadata_regions_[rank_].size > 0) {
                ::munmap(metadata_regions_[rank_].address, metadata_regions_[rank_].size);
                metadata_regions_[rank_].address = nullptr;
            }
            if (metadata_handles_[rank_] != ShmProviderT::INVALID_HANDLE) {
                ShmProviderT::shm_close(metadata_handles_[rank_]);
                metadata_handles_[rank_] = ShmProviderT::INVALID_HANDLE;
            }
            if (is_owner_for_process_[rank_]) {
                ShmProviderT::shm_unlink(mname);
            }
        }
    }

    void unlink_process_shms(int dead_pid) {
        std::string name = ShmProviderT::shm_name(heap_id_, dead_pid, METADATA, 0);
        if (metadata_regions_[dead_pid].address && metadata_regions_[dead_pid].size > 0) {
            ::munmap(metadata_regions_[dead_pid].address, metadata_regions_[dead_pid].size);
            metadata_regions_[dead_pid].address = nullptr;
            metadata_regions_[dead_pid].size = 0;
        }
        if (metadata_handles_[dead_pid] != ShmProviderT::INVALID_HANDLE) {
            ShmProviderT::shm_close(metadata_handles_[dead_pid]);
            metadata_handles_[dead_pid] = ShmProviderT::INVALID_HANDLE;
        }
        ShmProviderT::shm_unlink(name);

        for (int b = 0; b < DATA_BRACKETS; ++b) {
            RegionType rt = static_cast<RegionType>(b + 1);
            for (size_t s = 0; s < segments_[dead_pid][b].size(); ++s) {
                name = ShmProviderT::shm_name(heap_id_, dead_pid, rt, static_cast<int>(s));
                auto& seg = segments_[dead_pid][b][s];
                if (seg.region.address && seg.region.size > 0) {
                    ::munmap(seg.region.address, seg.region.size);
                    seg.region.address = nullptr;
                    seg.region.size = 0;
                }
                if (seg.handle != ShmProviderT::INVALID_HANDLE) {
                    ShmProviderT::shm_close(seg.handle);
                    seg.handle = ShmProviderT::INVALID_HANDLE;
                }
                if constexpr (ShmProviderT::has_reliable_unreferenced_check) {
                    while (!ShmProviderT::shm_is_unreferenced(name)) {
                        ::usleep(1000);
                    }
                }
                ShmProviderT::shm_unlink(name);
            }
        }

        is_owner_for_process_[dead_pid] = false;

        // Notify the global layer to clear slab metadata for this dead
        // process. Without this, find_process() can still return the
        // dead pid, and freed offsets in that pid's slab range are
        // silently leaked (TODO §1.3).
        auto fn = unlink_process_fn().load(std::memory_order_acquire);
        if (fn) fn(dead_pid);
    }

    ~DistributedShmBackend() {
        if (rank_ < 0) return;
        LOG_INFO("~DistributedShmBackend: starting cleanup (pid=" << rank_ << ")");
        uffd_uninstall();
        LOG_INFO("~DistributedShmBackend: uffd_uninstall done");
        fh_uninstall();
        LOG_INFO("~DistributedShmBackend: fh_uninstall done");

        if constexpr (ShmProviderT::has_reliable_unreferenced_check) {
            // §5c cleanup flow for UBSE (multi-proc/node aware):
            // 1. Decrement node_proc_count FIRST — detach_all_regions
            //    checks it to decide whether to skip own regions
            //    (am_last → skip own, let unlink_node_shms handle them).
            // 2. detach_all_regions (remote always; own only if NOT last).
            // 3. clear_bootstrap_slot.
            // 4. If am_last: detach_uffd_attached + wait + unlink_node_shms.
            // 5. cleanup_bootstrap_mapping.
            bool am_last_on_node = false;
            if (bootstrap_block_ && my_node_index_ < MAX_PROCESSES) {
                uint32_t prev = bootstrap_block_->node_proc_count[my_node_index_]
                    .fetch_sub(1, std::memory_order_acq_rel);
                am_last_on_node = (prev == 1);
            }

            // Collect shm names BEFORE detach_all_regions (which
            // munmaps metadata, making segment directories unreadable).
            collect_node_shm_names();

            detach_all_regions();
            LOG_INFO("~DistributedShmBackend: detach_all_regions done");

            // Clear bootstrap slot BEFORE munmap + detach + wait.
            // bootstrap_block_ is still valid (munmap happens in
            // unmap_bootstrap_mapping below).
            // Discovery deadlock caveat: clearing the slot before
            // wait_for_unreferenced blocks late discovery. Accepted
            // edge case — see reset() in global.hpp for full rationale.
            clear_bootstrap_slot();
            LOG_INFO("~DistributedShmBackend: clear_bootstrap_slot done");

            // Release own bootstrap borrow (munmap + shm_detach_by_name).
            // shm_detach_by_name MUST be after munmap (UBSE 1005 if
            // active mmap) and BEFORE wait_for_unreferenced (releases
            // own borrow so wait only blocks on OTHERS).
            std::string bs_detach_name;
            bool bs_should_detach = false;
            release_bootstrap_borrow(bs_detach_name, bs_should_detach);
            unmap_bootstrap_mapping(bs_detach_name, bs_should_detach);
            LOG_INFO("~DistributedShmBackend: bootstrap borrow released + unmapped");

            if (am_last_on_node) {
                detach_uffd_attached();
                LOG_INFO("~DistributedShmBackend: detach_uffd_attached done");
                wait_for_unreferenced();
                LOG_INFO("~DistributedShmBackend: wait_for_unreferenced done");
                unlink_node_shms();
                LOG_INFO("~DistributedShmBackend: unlink_node_shms done");
            } else {
                {
                    std::lock_guard<std::mutex> lk(g_uffd_attached_mtx);
                    g_uffd_attached.clear();
                }
            }
        } else {
            // POSIX path (is_single_node=true, no refcount):
            clear_bootstrap_slot();
            LOG_INFO("~DistributedShmBackend: clear_bootstrap_slot done");
            cleanup_remote_regions();
            cleanup_own_shms();
            // POSIX: also clean up uffd-attached segments (handles are just
            // fds, shm_close = close(fd). Not strictly necessary since
            // process exit closes fds, but keeps /proc/self/maps clean
            // and consistent with the UBSE path.
            {
                std::lock_guard<std::mutex> lk(g_uffd_attached_mtx);
                for (auto& e : g_uffd_attached) {
                    if (e.addr) {
                        ::munmap(e.addr, e.size);
                    }
                    if (e.size > 0) {
                        ShmHandle h;
                        std::memcpy(&h, e.handle_buf, sizeof(ShmHandle));
                        if (h != ShmProviderT::INVALID_HANDLE) {
                            // §10: shm_close_fd (POSIX: same as shm_close).
                            ShmProviderT::shm_close_fd(h);
                        }
                    }
                }
                g_uffd_attached.clear();
            }
            cleanup_bootstrap_mapping();
            LOG_INFO("~DistributedShmBackend: cleanup_bootstrap_mapping done");
            // R5: Don't call cleanup_bootstrap(heap_id_) — the bootstrap shm
            // is shared across all nodes. Let the cleanup script handle it.
            // (The old code called cleanup_bootstrap for rank_==0, which
            // could SIGBUS other procs on the same node if they're still
            // accessing the bootstrap shm.)
        }
        LOG_INFO("~DistributedShmBackend: releasing reservation");
        release_reservation();
        LOG_INFO("~DistributedShmBackend: cleanup complete");
    }
};

// -------------------------------------------------------------------------
// extern template declarations — suppress implicit instantiation in user
// code. The actual instantiations live in libuballoc.so
// (src/uballoc_instances.cpp), compiled once.
//
// Users who want a custom ShmProvider should #define UBALLOC_NO_EXTERN_TEMPLATE
// before including any uballoc header to remove these declarations and
// restore implicit-instantiation (header-only) behavior.
// -------------------------------------------------------------------------
#ifndef UBALLOC_NO_EXTERN_TEMPLATE
#ifdef UBALLOC_USE_UBSE
extern template class DistributedShmBackend<UBShmProvider>;
#else
extern template class DistributedShmBackend<PosixShmProvider>;
#endif
#endif

}
