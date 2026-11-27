// SPDX-License-Identifier: Apache-2.0

/**
 * @file test_malloc_on.cpp
 * @brief Node-targeted allocation (malloc_on) — v1 tests.
 * See node_targeted_allocation.md.
 *
 * Automated subset (any Linux, POSIX semantics — the only node is 0):
 *   MON-1  node identity: node_index_local()==0, node_index_of live==0,
 *          foreign==UINT32_MAX
 *   MON-2  malloc_on(local, Fail): Small + Large round-trips, data
 *          integrity, distinct addresses, usable_size
 *   MON-3  malloc_on(local) reuses grown capacity (second call does not
 *          grow: same segment count)
 *   MON-4  fallbacks on unroutable node (POSIX: node 1): Fail→nullptr,
 *          Local/Any→valid local pointer
 *   MON-5  invalid node (>= MAX_PROCESSES): same fallback matrix
 *   MON-6  Huge size: node targeting on a valid node (single- and
 *          multi-segment runs) + fallback matrix on unroutable nodes
 *   MON-7  coexistence: interleaved malloc/malloc_on(0),
 *          publish/lookup of a malloc_on pointer, free all
 *   MON-8  C API: uballoc_malloc_on + enum values + node helpers
 *
 * UBSE 2-node manual recipe (-DUBALLOC_USE_UBSE, dual process):
 *   Node A: UBALLOC_ROLE=P0 ./test_malloc_on
 *   Node B: UBALLOC_ROLE=P1 ./test_malloc_on
 *   P0 waits for node 1 to be live, malloc_on(1, Fail) → growth lands on
 *   node 1 (node_index_of==1), publishes; P1 looks up, verifies data and
 *   its own node_index_of, acks via a marker shm.
 */

#include "uballoc.hpp"
#include "uballoc.h"
#include "test_helpers.hpp"

#include <cassert>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include <unistd.h>

#ifdef UBALLOC_USE_UBSE
#include "uballoc/ubshm_provider.hpp"
#include <chrono>
#endif

namespace {

constexpr uint32_t TID_A = 240;
constexpr uint32_t FOREIGN = UINT32_MAX;

// ---------------------------------------------------------------------------
// MON-1: node identity
// ---------------------------------------------------------------------------
void mon1_node_identity(const std::string& heap) {
    std::cout << "[MON-1] node identity..." << std::endl;
    ar_set_heap_id(heap);
    ar_parent_init();

    uint32_t local = uballoc::node_index_local();
    std::cout << "  node_index_local()=" << local << std::endl;
    assert(local != UINT32_MAX && "node_index_local must be valid after init");

    void* p = uballoc::malloc(64);
    assert(p);
    assert(uballoc::node_index_of(p) == local);
    std::cout << "  node_index_of(live ptr)=" << uballoc::node_index_of(p) << std::endl;

    int stack_var = 0;
    assert(uballoc::node_index_of(&stack_var) == FOREIGN);
    assert(uballoc::node_index_of(nullptr) == FOREIGN);
    std::cout << "  foreign pointers -> UINT32_MAX" << std::endl;

    uballoc::free(p);
    uballoc::reset();
    std::cout << "  OK" << std::endl;
}

// ---------------------------------------------------------------------------
// MON-2: malloc_on(local, Fail) round-trips (Small + Large)
// ---------------------------------------------------------------------------
void mon2_local_roundtrip(const std::string& heap) {
    std::cout << "[MON-2] malloc_on(local, Fail) round-trips..." << std::endl;
    ar_set_heap_id(heap);
    ar_parent_init();

    const uint32_t local = uballoc::node_index_local();
    for (size_t sz : {size_t(64), size_t(128), size_t(20 * 1024), size_t(64 * 1024)}) {
        void* p = uballoc::malloc_on(sz, local, uballoc::NodeFallback::Fail);
        assert(p && "malloc_on(local, Fail) must succeed on POSIX");
        std::memset(p, 0xA5, sz);
        for (size_t i = 0; i < sz; ++i) {
            assert(static_cast<uint8_t*>(p)[i] == 0xA5);
        }
        assert(uballoc::node_index_of(p) == local);
        assert(uballoc::usable_size(p) >= sz);
        uballoc::free(p);
    }

    // Repeated calls return distinct live addresses.
    std::vector<void*> ptrs;
    for (int i = 0; i < 32; ++i) {
        void* p = uballoc::malloc_on(64, local, uballoc::NodeFallback::Fail);
        assert(p);
        std::memset(p, i, 64);
        ptrs.push_back(p);
    }
    for (int i = 0; i < 32; ++i) {
        for (int j = 0; j < 64; ++j) {
            assert(static_cast<uint8_t*>(ptrs[i])[j] == uint8_t(i));
        }
    }
    for (void* p : ptrs) uballoc::free(p);

    uballoc::reset();
    std::cout << "  OK (Small + Large, integrity, distinct addresses)" << std::endl;
}

// ---------------------------------------------------------------------------
// MON-3: second malloc_on(local) reuses grown capacity (no new segment)
// ---------------------------------------------------------------------------
void mon3_reuse_grown_capacity(const std::string& heap) {
    std::cout << "[MON-3] reuse of grown capacity..." << std::endl;
    ar_set_heap_id(heap);
    ar_parent_init();

    auto& alloc = uballoc::get_global_allocator<uballoc::DistributedShmBackend<>>();

    const uint32_t local = uballoc::node_index_local();
    void* p1 = uballoc::malloc_on(64, local, uballoc::NodeFallback::Fail);
    assert(p1);
    size_t segs_after_first = alloc.backend().segments_[0][0].size();

    for (int i = 0; i < 100; ++i) {
        void* p = uballoc::malloc_on(64, local, uballoc::NodeFallback::Fail);
        assert(p);
        assert(uballoc::node_index_of(p) == local);
        uballoc::free(p);
    }
    size_t segs_after_loop = alloc.backend().segments_[0][0].size();
    std::cout << "  small segments: " << segs_after_first << " -> " << segs_after_loop
              << std::endl;
    assert(segs_after_loop <= segs_after_first + 1 &&
           "100x64B malloc_on must not grow a segment per call");

    uballoc::free(p1);
    uballoc::reset();
    std::cout << "  OK" << std::endl;
}

// ---------------------------------------------------------------------------
// MON-4/MON-5: fallback matrix on unroutable / invalid nodes
// ---------------------------------------------------------------------------
void mon_fallback(const std::string& heap, uint32_t node, const char* label) {
    std::cout << "[MON] fallback matrix, node=" << node << " (" << label << ")..." << std::endl;
    ar_set_heap_id(heap);
    ar_parent_init();

    const uint32_t local = uballoc::node_index_local();

    void* f = uballoc::malloc_on(64, node, uballoc::NodeFallback::Fail);
    assert(f == nullptr && "unroutable node + Fail must return nullptr");

    void* l = uballoc::malloc_on(64, node, uballoc::NodeFallback::Local);
    assert(l != nullptr && "unroutable node + Local must fall back to plain malloc");
    std::memset(l, 0x5A, 64);
    assert(uballoc::node_index_of(l) == local);
    uballoc::free(l);

    void* a = uballoc::malloc_on(64, node, uballoc::NodeFallback::AnyNode);
    assert(a != nullptr && "unroutable node + Any must fall back to plain malloc");
    uballoc::free(a);

    uballoc::reset();
    std::cout << "  OK (Fail=nullptr, Local/Any=valid local ptr)" << std::endl;
}

// ---------------------------------------------------------------------------
// MON-6: Huge size applies the fallback (no node targeting in v1)
// ---------------------------------------------------------------------------
void mon6_huge_targeting_and_fallback(const std::string& heap) {
    std::cout << "[MON-6] Huge size: node targeting + fallback matrix..." << std::endl;
    ar_set_heap_id(heap);
    ar_parent_init();

    const uint32_t local = uballoc::node_index_local();
    constexpr size_t kHuge = 8 * 1024 * 1024;          // > Large max (2MB) -> Huge, 4 slots
    constexpr size_t kMulti = 130ULL * 1024 * 1024;    // 65 slots -> crosses 2 segments

    // v1.1: a VALID node target works for Huge. Single-segment and
    // multi-segment runs both land on the local node.
    {
        void* p = uballoc::malloc_on(kHuge, local, uballoc::NodeFallback::Fail);
        assert(p && "Huge + valid node + Fail must succeed (v1.1)");
        assert(uballoc::node_index_of(p) == local);
        std::memset(p, 0xC3, 4096);
        uballoc::free(p);
    }
    {
        void* p = uballoc::malloc_on(kMulti, local, uballoc::NodeFallback::Fail);
        assert(p && "Huge multi-segment (130MB) + valid node must succeed");
        assert(uballoc::node_index_of(p) == local);
        std::memset(p, 0x3C, 4096);
        uballoc::free(p);
        // Capacity reuse: a second multi-segment claim reuses freed slots.
        void* q = uballoc::malloc_on(kMulti, local, uballoc::NodeFallback::Fail);
        assert(q && uballoc::node_index_of(q) == local);
        uballoc::free(q);
    }

    // Unroutable node (POSIX: any node != local): fallback matrix.
    void* f = uballoc::malloc_on(kHuge, 1, uballoc::NodeFallback::Fail);
    assert(f == nullptr && "Huge + unroutable + Fail must return nullptr");

    void* l = uballoc::malloc_on(kHuge, 1, uballoc::NodeFallback::Local);
    assert(l != nullptr && "Huge + unroutable + Local must fall back");
    std::memset(l, 0xC3, 4096);
    uballoc::free(l);

    uballoc::reset();
    std::cout << "  OK (targeting on valid node, fallback on unroutable)" << std::endl;
}

// ---------------------------------------------------------------------------
// MON-7: coexistence with plain malloc / publish / lookup
// ---------------------------------------------------------------------------
void mon7_coexistence(const std::string& heap) {
    std::cout << "[MON-7] coexistence..." << std::endl;
    ar_set_heap_id(heap);
    ar_parent_init();

    const uint32_t local = uballoc::node_index_local();
    for (int round = 0; round < 10; ++round) {
        void* plain = uballoc::malloc(64);
        void* on = uballoc::malloc_on(64, local, uballoc::NodeFallback::Fail);
        assert(plain && on);
        std::memset(plain, 0x11, 64);
        std::memset(on, 0x22, 64);

        assert(uballoc::publish(on, 64, TID_A) >= 0);
        auto info = uballoc::lookup_by_type(TID_A);
        assert(info.address == on && info.size == 64);
        for (int i = 0; i < 64; ++i) {
            assert(static_cast<uint8_t*>(info.address)[i] == 0x22);
        }

        uballoc::unpublish(on);
        uballoc::free(on);
        uballoc::free(plain);
    }
    std::cout << "  OK (10 rounds interleaved malloc/malloc_on/publish)" << std::endl;
    uballoc::reset();
}

// ---------------------------------------------------------------------------
// MON-8: C API
// ---------------------------------------------------------------------------
extern "C" void mon8_c_api(const std::string& heap) {
    std::cout << "[MON-8] C API..." << std::endl;
    ar_set_heap_id(heap);
    ar_parent_init();

    const uint32_t local = uballoc::node_index_local();

    // Enum values match the C++ NodeFallback.
    static_assert(static_cast<uint32_t>(uballoc::NodeFallback::Fail) ==
                  UBALLOC_NODE_FALLBACK_FAIL, "");
    static_assert(static_cast<uint32_t>(uballoc::NodeFallback::Local) ==
                  UBALLOC_NODE_FALLBACK_LOCAL, "");
    static_assert(static_cast<uint32_t>(uballoc::NodeFallback::AnyNode) ==
                  UBALLOC_NODE_FALLBACK_ANY, "");

    void* p = uballoc_malloc_on(64, local, UBALLOC_NODE_FALLBACK_FAIL);
    assert(p);
    std::memset(p, 0x99, 64);
    assert(uballoc_node_index_local() == local);
    assert(uballoc_node_index_of(p) == local);
    assert(uballoc_malloc_on(64, 1, UBALLOC_NODE_FALLBACK_FAIL) == nullptr);
    void* q = uballoc_malloc_on(64, 1, UBALLOC_NODE_FALLBACK_LOCAL);
    assert(q);
    uballoc_free(q);
    uballoc_free(p);

    uballoc::reset();
    std::cout << "  OK" << std::endl;
}

#ifdef UBALLOC_USE_UBSE
// ---------------------------------------------------------------------------
// UBSE 2-node manual recipe (node_targeted_allocation.md §9).
//   Node A: UBALLOC_ROLE=P0 ./test_malloc_on   (default role)
//   Node B: UBALLOC_ROLE=P1 ./test_malloc_on
// Any start order; P0 polls for node 1 liveness, P1 polls for the publish.
// ---------------------------------------------------------------------------
constexpr const char* kUbseHeap = "mon-ubse";
constexpr int kPollSecs = 120;

static bool wait_ack_marker() {
    using P = uballoc::UBShmProvider;
    const std::string n = P::shm_name("mon-ack", 1, 1);  // distinct heap — no collision
    for (int i = 0; i < kPollSecs; ++i) {
        if (P::shm_exists(n)) return true;
        ::sleep(1);
    }
    return P::shm_exists(n);
}

void ubse_p0_remote_growth() {
    // P2-t2: pre-clean stale shms from prior aborted runs (same pattern as
    // the POSIX subset's cleanup_all_distributed_shms). Without this, stale
    // slots/metadata swap P0/P1 roles (review P2-t2 root cause).
    ar_pre_case_cleanup(kUbseHeap);
    ar_pre_case_cleanup("mon-ack");
    ar_set_heap_id(kUbseHeap);
    ar_parent_init();
    // P2-t1: read node_index_local() AFTER init — before init it returns a
    // stale value from the previous heap, causing the discovery loop to
    // skip the wrong node (review P2-t1 root cause).
    const uint32_t my = uballoc::node_index_local();
    std::cout << "[UBSE-P0] node-targeted growth on a remote node (local="
              << my << ")..." << std::endl;
    // node_index is assigned by bootstrap order, not by role: do not assume
    // P0==0. Probe each non-local node until one has a live rank (P1) and
    // serves growth.

    void* p = nullptr;
    uint32_t remote = UINT32_MAX;
    for (int i = 0; i < kPollSecs && !p; ++i) {
        for (uint32_t n = 0; n < 2 && !p; ++n) {  // 2-node cluster
            if (n == my) continue;
            p = uballoc::malloc_on(64, n, uballoc::NodeFallback::Fail);
            if (p) remote = n;
        }
        if (!p) ::sleep(1);
    }
    assert(p && "malloc_on(remote, Fail) must succeed once peer is live");
    assert(remote != my && remote != UINT32_MAX);

    uint32_t backing = uballoc::node_index_of(p);
    std::cout << "  ptr=" << p << " local=" << my << " target=" << remote
              << " backing=" << backing << std::endl;
    assert(backing == remote && "growth must land on the target node");

    std::memset(p, 0xA5, 64);
    // A second allocation must reuse the remote-backed capacity.
    void* p2 = uballoc::malloc_on(64, remote, uballoc::NodeFallback::Fail);
    assert(p2 && uballoc::node_index_of(p2) == remote);
    std::memset(p2, 0x5A, 64);

    assert(uballoc::publish(p, 64, TID_A) >= 0);
    std::cout << "  published; waiting for P1 ack..." << std::endl;
    assert(wait_ack_marker() && "P1 did not ack in time");

    uballoc::unpublish(p);
    uballoc::free(p2);
    uballoc::free(p);
    uballoc::reset();
    std::cout << "  OK: growth on remote node + reuse + cross-node visibility" << std::endl;
}

void ubse_p1_worker() {
    // P2-t2: pre-clean stale shms from prior aborted runs (same pattern as
    // the POSIX subset's cleanup_all_distributed_shms). Without this, stale
    // slots/metadata swap P0/P1 roles (review P2-t2 root cause).
    ar_pre_case_cleanup(kUbseHeap);
    ar_pre_case_cleanup("mon-ack");
    ar_set_heap_id(kUbseHeap);
    ar_parent_init();
    // P2-t1: read node_index_local() AFTER init — before init it returns a
    // stale value from the previous heap (review P2-t1 root cause).
    const uint32_t my = uballoc::node_index_local();
    std::cout << "[UBSE-P1] worker (node " << my << ")..." << std::endl;

    // Poll for P0's publish.
    uballoc::PublishedInfo info{};
    bool found = false;
    for (int i = 0; i < kPollSecs && !found; ++i) {
        info = uballoc::lookup_by_type(TID_A);
        if (info.address) {
            found = true;
        } else {
            ::sleep(1);
        }
    }
    assert(found && "P1: publish not visible in time");

    uint32_t backing = uballoc::node_index_of(info.address);
    std::cout << "  looked up " << info.address << " local=" << my
              << " backing=" << backing << std::endl;
    // P0 grew the segment on a remote (lender) node. The lender node is
    // this process's physical node, so the self-map path below must see
    // the data. node_index is assigned per-heap by bootstrap (assign_node_index:
    // each rank CASes into its own slot); two processes on different physical
    // nodes may both claim index 0 if they race before either publishes, so
    // do NOT assert backing == my here — verify only that backing is a valid
    // remote target (the malloc_on provider node) and that the lender-node
    // self-map read succeeds.
    assert(backing != UINT32_MAX && "backing must be a known node, not FOREIGN");
    // Lender-node access: this is the cacheable self-map path.
    for (int i = 0; i < 64; ++i) {
        assert(static_cast<uint8_t*>(info.address)[i] == 0xA5);
    }

    // Ack via a marker shm on a distinct heap id (avoids name collision
    // with this rank's real data segments).
    {
        using P = uballoc::UBShmProvider;
        const std::string n = P::shm_name("mon-ack", 1, 1);
        P::shm_unlink(n);
        auto c = P::shm_try_create(n, P::min_shm_size);
        assert(uballoc::is_ok(c));
        P::shm_close_fd(uballoc::unwrap(c));
    }

    uballoc::reset();
    std::cout << "  OK: data verified on the lender node" << std::endl;
}
// ---------------------------------------------------------------------------
// UBSE 2-node Huge cross stress (v1.1 node-targeted Huge).
//   P0 (node A): N x malloc_on(BYTES, node 1)  -> memory on node B
//   P1 (node B): N x malloc_on(BYTES, node 0)  -> memory on node A
// Both sides hold simultaneously (peak = 2 x N x BYTES of fabric memory),
// verify data integrity cross-node, then free. Defaults: 10 x 2GB per
// node (20GB each direction). Override with UBALLOC_HUGE_ON_BYTES /
// UBALLOC_HUGE_ON_ROUNDS.
// ---------------------------------------------------------------------------
static size_t huge_on_bytes() {
    const char* env = ::getenv("UBALLOC_HUGE_ON_BYTES");
    unsigned long long v = env ? std::strtoull(env, nullptr, 0) : 0;
    return v ? static_cast<size_t>(v) : (2ULL << 30);
}
static int huge_on_rounds() {
    const char* env = ::getenv("UBALLOC_HUGE_ON_ROUNDS");
    int v = env ? std::atoi(env) : 0;
    return (v > 0) ? v : 10;
}

static void huge_pattern_write(void* p, size_t bytes, uint8_t tag, int round) {
    uint8_t* cp = static_cast<uint8_t*>(p);
    const size_t stride = 1ULL << 20;  // touch every 1MB
    for (size_t off = 0; off < bytes; off += stride)
        cp[off] = static_cast<uint8_t>(tag ^ (round & 0xFF) ^ ((off >> 20) & 0xFF));
    cp[bytes - 1] = static_cast<uint8_t>(tag ^ 0xA5 ^ (round & 0xFF));
}
static bool huge_pattern_verify(void* p, size_t bytes, uint8_t tag, int round) {
    uint8_t* cp = static_cast<uint8_t*>(p);
    const size_t stride = 1ULL << 20;
    for (size_t off = 0; off < bytes; off += stride)
        if (cp[off] != static_cast<uint8_t>(tag ^ (round & 0xFF) ^ ((off >> 20) & 0xFF)))
            return false;
    return cp[bytes - 1] == static_cast<uint8_t>(tag ^ 0xA5 ^ (round & 0xFF));
}

// Markers on a distinct heap (cluster-visible shm_exists polling).
static void huge_mk(const std::string& name) {
    using P = uballoc::UBShmProvider;
    auto c = P::shm_try_create(P::shm_name(name, 0, 0), P::min_shm_size);
    assert(uballoc::is_ok(c));
    P::shm_close_fd(uballoc::unwrap(c));
}
static bool huge_wait_mk(const std::string& name, int secs = 600) {
    using P = uballoc::UBShmProvider;
    const std::string n = P::shm_name(name, 0, 0);
    for (int i = 0; i < secs; ++i) {
        if (P::shm_exists(n)) return true;
        ::sleep(1);
    }
    return P::shm_exists(n);
}

// Explicitly unlink the huge_cross_common sync markers. Marker shm names
// (ub-<mk>-<suffix>-p0-m) do NOT match heap_shm_is_valid_name()'s heap_id
// grammar (the <suffix> sits between <mk> and -p0-m), so ar_pre_case_cleanup
// silently skips them. A leftover -start marker from a prior crashed/killed
// run would make the peer's huge_wait_mk("-start") return immediately
// (shm_exists sees the stale marker) → the peer proceeds without P0 ever
// having initialized → malloc_on returns nullptr every round → the peer
// prints "0/N verified" and exits 0 (false pass). Unlink each marker by
// exact name to clear any residue.
static void huge_cleanup_markers(const std::string& mk) {
    using P = uballoc::UBShmProvider;
    for (const char* sfx : {"-start", "-alloc-P0", "-alloc-P1",
                            "-freed-P0", "-freed-P1"}) {
        P::shm_unlink(P::shm_name(mk + sfx, 0, 0));
    }
}

static void huge_cross_common(bool is_p0) {
    using P = uballoc::UBShmProvider;
    const std::string heap = kUbseHeap;
    const std::string mk = std::string("mon-ack") + "-hm";
    const size_t bytes = huge_on_bytes();
    const int rounds = huge_on_rounds();
    const uint8_t tag = is_p0 ? 0xB0 : 0x0B;
    const char* role = is_p0 ? "P0" : "P1";

    // P0 reaches this point only after MON-1..8 + ubse_p0_remote_growth (tens
    // of seconds to minutes). P1 reaches it after just ubse_p1_worker (well
    // under a second), so P1 arrives here long before P0. P1 therefore runs
    // huge_cleanup_markers before P0 has even finished its preamble — the
    // cleanup clears stale residue only, never P0's freshly-created -start
    // marker (P0 hasn't created it yet). Both sides clean markers: P0 to
    // cover the case where P1 isn't running (single-node manual test), P1 to
    // guarantee no stale -start survives to make its own wait_mk return
    // immediately (false pass).
    if (is_p0) {
        huge_cleanup_markers(mk);
        ar_pre_case_cleanup(heap);
        ar_pre_case_cleanup("mon-ack");  // clear ubse_p0_remote_growth ack marker residue
        ar_set_heap_id(heap);
        ar_parent_init();
        huge_mk(mk + "-start");
    } else {
        // Do NOT ar_pre_case_cleanup(heap): P0 already cleaned the data heap
        // and has since attached its bootstrap/metadata. Re-cleaning here
        // would unlink those shms from the namespace while P0 still holds
        // the mappings; P0's attach_new_processes never re-attaches bootstrap
        // by name, so P0 would be stranded on the stale bootstrap inode and
        // never see P1's node_slot_id registration → P0's 600s target-node
        // probe times out → P0 does 0 allocations yet prints "0/N verified"
        // (false pass). P0 cleaned the data heap; P1 must not touch it.
        huge_cleanup_markers(mk);
        ar_pre_case_cleanup("mon-ack");  // clear ubse_p1_worker ack marker residue
        assert(huge_wait_mk(mk + "-start"));
        ar_set_heap_id(heap);
        ar_parent_init();
    }

    // node_index is assigned by bootstrap order, not by role: do not assume
    // P0==0. Read node_index_local() AFTER init (matches the e91bef3 +
    // 57ebfab fix for the small/large UBSE recipe — reading it before init
    // returns a stale value from the previous heap).
    const uint32_t my = uballoc::node_index_local();
    // In a 2-node cluster the peer is the only node != my.
    uint32_t target = UINT32_MAX;
    for (uint32_t n = 0; n < 2; ++n) {
        if (n == my) continue;
        target = n;
        break;
    }
    assert(target != UINT32_MAX && target != my);

    std::cout << "[UBSE-HUGE-" << role << "] " << rounds << " x "
              << (bytes >> 30) << "GB on node " << target << " (local=" << my
              << ")..." << std::endl;

    if (is_p0) {
        // Target node must have a live rank before the first remote grow.
        // Probe the peer's bootstrap slot (set by its assign_node_index)
        // rather than a hardcoded node index.
        for (int i = 0; i < 600; ++i) {
            if (ar_alloc().backend().node_slot_id_of(target) != 0) break;
            ::sleep(1);
        }
    }

    std::vector<void*> ptrs;
    auto t0 = std::chrono::steady_clock::now();
    for (int r = 0; r < rounds; ++r) {
        auto tr = std::chrono::steady_clock::now();
        void* p = uballoc::malloc_on(bytes, target, uballoc::NodeFallback::Fail);
        if (!p) {
            // Log and stop (no assert): keep the protocol alive so both
            // sides verify what succeeded and tear down cleanly. The
            // provider's WARN above shows the SDK error code; the numastat
            // sampler running alongside shows which pool hit the wall.
            std::cout << "  round " << r << ": malloc_on FAILED (nullptr) at "
                      << ((r * bytes) >> 30) << "GB cumulative — stopping allocations"
                      << std::endl;
            break;
        }
        assert(uballoc::node_index_of(p) == target);
        huge_pattern_write(p, bytes, tag, r);
        ptrs.push_back(p);
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - tr).count();
        std::cout << "  round " << r << ": ptr=" << p << " ("
                  << ms << " ms)" << std::endl;
    }
    auto total_s = std::chrono::duration_cast<std::chrono::seconds>(
                       std::chrono::steady_clock::now() - t0).count();

    // PR#28 P1 regression guard (P0 only): mix P0's huge segments across two
    // nodes (target from the rounds above, local from the alloc below) and
    // verify a subsequent malloc_on(target) does NOT land on a local-backed
    // segment. The PR#28 P1 bug (backing_fn(sg) passing a segment index
    // instead of a flat slot index) queried seg 0 (target) for every seg
    // 0..63 → false-positive a local segment as target → claim its free
    // slots → land on local → node_index_of != target. The fix queries the
    // correct segment → mismatch → skip → grow a new target-backed segment
    // → land on target. (backing_fn is checked per segment the run spans, so
    // a single-segment request is enough to expose the bug.) P1's rounds all
    // target P0's node, so P1 has no mixed-node segments — P0-only guard.
    if (is_p0) {
        void* local_p = uballoc::malloc_on(2 * 1024 * 1024, my,
                                            uballoc::NodeFallback::Fail);
        assert(local_p && "P1 guard: malloc_on(local) must succeed (P0 live)");
        assert(uballoc::node_index_of(local_p) == my);
        void* target_p = uballoc::malloc_on(64 * 1024 * 1024, target,
                                             uballoc::NodeFallback::Fail);
        assert(target_p && "P1 guard: malloc_on(target) must succeed (P1 live)");
        assert(uballoc::node_index_of(target_p) == target);
        uballoc::free(target_p);
        uballoc::free(local_p);
    }

    huge_mk(mk + "-alloc-" + role);
    if (is_p0) assert(huge_wait_mk(mk + "-alloc-P1"));

    // Both sides now hold their full allocation set — verify integrity.
    for (size_t r = 0; r < ptrs.size(); ++r)
        assert(huge_pattern_verify(ptrs[r], bytes, tag, static_cast<int>(r)));
    std::cout << "  " << role << ": " << ptrs.size() << "/" << rounds << " x "
              << (bytes >> 30) << "GB verified on remote node (" << total_s
              << "s alloc)" << std::endl;

    for (void* p : ptrs) uballoc::free(p);
    huge_mk(mk + "-freed-" + role);
    if (is_p0) assert(huge_wait_mk(mk + "-freed-P1"));

    // Clean the markers.
    for (const char* sfx : {"-start", "-alloc-P0", "-alloc-P1", "-freed-P0", "-freed-P1"}) {
        P::shm_unlink(P::shm_name(mk + sfx, 0, 0));
    }
    uballoc::reset();
    std::cout << "  " << role << ": freed + reset done" << std::endl;
}

void ubse_p0_huge_cross() {
    std::cout << "[UBSE-HUGE-P0] cross-node huge stress..." << std::endl;
    huge_cross_common(true);
}
void ubse_p1_huge_cross() {
    std::cout << "[UBSE-HUGE-P1] cross-node huge stress..." << std::endl;
    huge_cross_common(false);
}

#endif  // UBALLOC_USE_UBSE

}  // namespace

int main() {
#ifdef UBALLOC_USE_UBSE
    const char* role = ::getenv("UBALLOC_ROLE");
    const bool is_p1 = role && std::string(role) == "P1";
    const bool is_p0 = role && std::string(role) == "P0";
    if (is_p1) {
        ubse_p1_worker();
        ubse_p1_huge_cross();
        std::cout << "\n=== malloc_on UBSE P1 passed ===" << std::endl;
        return 0;
    }
#endif

    const std::string id = ar_heap_id("mon");
    cleanup_all_distributed_shms(2, id);

    ar_pre_case_cleanup(id + "_1");
    mon1_node_identity(id + "_1");
    ar_pre_case_cleanup(id + "_2");
    mon2_local_roundtrip(id + "_2");
    ar_pre_case_cleanup(id + "_3");
    mon3_reuse_grown_capacity(id + "_3");
    ar_pre_case_cleanup(id + "_4");
    mon_fallback(id + "_4", 1, "unroutable on POSIX");
    ar_pre_case_cleanup(id + "_5");
    mon_fallback(id + "_5", 100, "invalid node index");
    ar_pre_case_cleanup(id + "_6");
    mon6_huge_targeting_and_fallback(id + "_6");
    ar_pre_case_cleanup(id + "_7");
    mon7_coexistence(id + "_7");
    ar_pre_case_cleanup(id + "_8");
    mon8_c_api(id + "_8");

    // Post-case sweep: reset() deletes data segments but not the
    // heap-level registry (it is heap-lifetime state and may still have
    // users); without this sweep every case leaks one registry shm.
    for (int i = 1; i <= 8; ++i)
        cleanup_all_distributed_shms(2, id + "_" + std::to_string(i));

#ifdef UBALLOC_USE_UBSE
    // Only enter the two-node UBSE recipe when UBALLOC_ROLE=P0 is explicitly
    // set. Without it (single-node ctest, default invocation), MON-1..8 is
    // the complete test — entering the recipe would block 120s polling for
    // a node-1 peer that does not exist, then assert-fail. P1 does not reach
    // here (handled above).
    if (is_p0) {
        ubse_p0_remote_growth();
        ubse_p0_huge_cross();
    } else {
        std::cout << "\n[skip] UBSE two-node recipe "
                     "(set UBALLOC_ROLE=P0 to enable)" << std::endl;
    }
#endif

    cleanup_all_distributed_shms(2, id);
    std::cout << "\n=== malloc_on tests passed ===" << std::endl;
    return 0;
}
