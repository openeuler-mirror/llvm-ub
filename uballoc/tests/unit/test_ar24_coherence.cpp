// SPDX-License-Identifier: Apache-2.0
//
// AR-24 Code-phase acceptance: Cacheable (CC) mapping framework.
//
// Two-phase acceptance per AR.md AR-24:
//   - Code phase (this test; mergeable now, feature-gated): CC create/map/
//     fallback + descriptor coherence attribute + POSIX equivalence (the
//     flag is a no-op on POSIX); feature absent → graceful degrade to NC + log.
//   - Campaign phase (fabric/vendor-gated; NOT here): probe-matrix, CC vs NC
//     baseline numbers, reproducible example, documentation.
//
// This test exercises the Code phase on whichever provider the suite runs on:
//   - POSIX single-node: CC is a no-op (equivalence). Allocations work, the
//     heap initializes, and grown data segments record a coherence contract
//     in SegmentDescriptor. Since POSIX has no NC/CC distinction, the
//     recorded contract is NC (coherence_flags==COHERENCE_NC) regardless of
//     the UBALLOC_COHERENCE env — that is the POSIX equivalence guarantee.
//   - UBSE: if the fabric supports Share(CC), segments are created CC and
//     the descriptor records COHERENCE_CC; if not, the provider degrades to
//     NC + log and the descriptor records COHERENCE_NC. Either way the
//     descriptor is the source of truth and the heap keeps working.
//
// The test never asserts a SPECIFIC coherence outcome (that is the Campaign
// phase) — it asserts the framework invariants: the heap works end-to-end
// with UBALLOC_COHERENCE=cc set, and every ready segment descriptor has a
// valid, CRC-consistent coherence_flags field.

#include "uballoc.hpp"
#include "test_helpers.hpp"
#include <iostream>
#include <cassert>
#include <cstring>
#include <string>
#include <vector>

extern "C" {
#include "uballoc.h"
}

static const char* kHeapId = "ar24-cc";

// AR-24 (a)+(e): POSIX equivalence — the CC flag is a no-op on the single-node
// POSIX provider. UBALLOC_COHERENCE=cc must NOT change allocation behavior:
// malloc/free round-trips work and the heap stays consistent.
static void test_posix_equivalence() {
    std::cout << "[AR-24] POSIX equivalence: CC flag is a no-op..." << std::endl;

    ar_set_heap_id(kHeapId);
    ::setenv("UBALLOC_COHERENCE", "cc", 1);
    ar_pre_case_cleanup(kHeapId);
    ar_parent_init();

    // Allocations of several size classes must succeed under CC mode.
    std::vector<void*> ptrs;
    for (size_t sz : {16u, 256u, 4096u, 1u << 20, 1u << 23}) {
        void* p = uballoc::malloc(sz);
        assert(p && "malloc must succeed under UBALLOC_COHERENCE=cc");
        std::memset(p, 0xA5, sz);  // touch the whole range
        ptrs.push_back(p);
    }
    // Free everything — the heap must not corrupt.
    for (void* p : ptrs) uballoc::free(p);

    // A second round reuses grown capacity.
    void* q = uballoc::malloc(2 << 20);
    assert(q);
    std::memset(q, 0x5A, 2 << 20);
    uballoc::free(q);

    // Re-init with an UNRECOGNIZED value must NOT abort (warns + NC default).
    // Use reset() (not soft_reset()): soft_reset() does NOT clear_bootstrap_slot,
    // so init()'s claim_rank would increment rank (0→1→2→...) on each re-init,
    // accumulating metadata segments for every previous rank (p0-m, p1-m, ...)
    // that reset() at the very end cannot fully clean (refcount > 1 on shared
    // metadata). reset() clears the slot so the next init reclaims rank 0.
    uballoc::reset();
    ar_pre_case_cleanup(kHeapId);
    ::setenv("UBALLOC_COHERENCE", "bogus", 1);
    ar_parent_init();
    void* r = uballoc::malloc(1024);
    assert(r);
    uballoc::free(r);

    // And explicit "nc" is accepted.
    uballoc::reset();
    ar_pre_case_cleanup(kHeapId);
    ::setenv("UBALLOC_COHERENCE", "nc", 1);
    ar_parent_init();
    void* s = uballoc::malloc(1024);
    assert(s);
    uballoc::free(s);

    ::unsetenv("UBALLOC_COHERENCE");
    uballoc::reset();
    ar_pre_case_cleanup(kHeapId);
    std::cout << "  POSIX equivalence: OK" << std::endl;
}

// AR-24 (c)+(e): the SegmentDescriptor gains a coherence attribute, covered
// by the CRC span, and every READY segment descriptor has a CRC-consistent
// coherence_flags. This is the "segments are the flag carrier" invariant —
// the descriptor is the source of truth that borrowers read to decide
// O_SYNC vs plain open. Verify the field exists, is initialized, is covered
// by CRC, and survives a grow.
static void test_descriptor_carries_coherence() {
    std::cout << "[AR-24] descriptor coherence attribute..." << std::endl;

    ar_set_heap_id(kHeapId);
    ::setenv("UBALLOC_COHERENCE", "cc", 1);
    ar_pre_case_cleanup(kHeapId);
    ar_parent_init();

    auto& alloc = ar_alloc();

    // Force growth in the Small bracket so a data segment is created and
    // its descriptor is published.
    void* p = uballoc::malloc(64);
    assert(p);

    // Walk every bracket/directory that P0 owns and validate the invariant.
    bool any_ready = false;
    constexpr int kBrackets = ArBackend::DATA_BRACKETS;
    for (int b = 0; b < kBrackets; ++b) {
        uballoc::SegmentDirectory* dir = alloc.backend().segment_directory(0, b);
        if (!dir) continue;
        uint32_t count = dir->count.load(std::memory_order_acquire);
        for (uint32_t s = 0; s < count && s < uballoc::MAX_SEGMENTS; ++s) {
            if (dir->descs[s].ready.load(std::memory_order_acquire) != 1u) continue;
            any_ready = true;
            // CRC must cover name+total_size+slab_count+provider_node+
            // coherence_flags (the new AR-24 field). A mismatch here means
            // the field is outside the CRC span (layout bug).
            uint32_t stored = dir->descs[s].crc32;
            uint32_t actual = dir->descs[s].compute_checksum();
            assert(stored == actual && "ready descriptor CRC must match");
            // coherence_flags is a defined bit (NC or CC), never garbage.
            uint32_t cf = dir->descs[s].coherence_flags;
            assert(cf == uballoc::SegmentDescriptor::COHERENCE_NC ||
                   cf == uballoc::SegmentDescriptor::COHERENCE_CC);
        }
    }
    assert(any_ready && "at least one ready data segment must exist after malloc");

    uballoc::free(p);
    ::unsetenv("UBALLOC_COHERENCE");
    // reset() + cleanup so the next case starts clean (soft_reset would
    // leave the bootstrap slot claimed and re-init would claim rank 1,
    // accumulating metadata segments across cases — the residue root cause).
    uballoc::reset();
    ar_pre_case_cleanup(kHeapId);
    std::cout << "  descriptor coherence attribute: OK" << std::endl;
}

// AR-24 graceful failure: an unrecognized UBALLOC_COHERENCE value is warned
// but not fatal — the heap initializes and serves allocations under the NC
// default. (Covered inside test_posix_equivalence; this is a focused echo.)
static void test_graceful_unrecognized() {
    std::cout << "[AR-24] graceful failure: unrecognized value → NC..." << std::endl;
    ar_set_heap_id(kHeapId);
    ::setenv("UBALLOC_COHERENCE", "weird-value", 1);
    ar_pre_case_cleanup(kHeapId);
    ar_parent_init();
    void* p = uballoc::malloc(512);
    assert(p);
    uballoc::free(p);
    ::unsetenv("UBALLOC_COHERENCE");
    uballoc::reset();
    ar_pre_case_cleanup(kHeapId);
    std::cout << "  graceful failure: OK" << std::endl;
}

// AR24-4 (Campaign-phase bridge, fabric-gated): CC-segment real-creation
// verification. test_descriptor_carries_coherence only asserts that
// coherence_flags is a VALID bit (NC or CC) — it deliberately does NOT assert
// which one, because under Share(Cacheable)- the create degrades to NC and
// that is not a code defect. This case asserts the STRONGER invariant: under
// UBALLOC_COHERENCE=cc, a ready data segment descriptor's coherence_flags MUST
// be COHERENCE_CC when the fabric honors UBS_MEM_FLAG_CACHEABLE (Share(Cacheable)+).
// When the fabric rejects it (ret=41 degrade-to-NC, Share(Cacheable)-), the
// descriptor is COHERENCE_NC and this case SKIPs (no FAIL) — same fabric gate
// model as the AR25 Campaign-phase cross-node protocol tests (not yet
// implemented; see test_ar25_cache_maintenance.cpp header).
//
// Detection: walk P0's segment directories (same path as
// test_descriptor_carries_coherence). If ANY ready data segment is CC, the
// fabric honored the flag → run the assertion. If ALL ready data segments are
// NC, the fabric degraded → SKIP. Either way, CRC must match.
static void test_cc_segment_real_creation() {
    std::cout << "[AR-24] CC-segment real creation (fabric-gated; SKIP if Share(CC)-)..." << std::endl;

    ar_set_heap_id(kHeapId);
    ::setenv("UBALLOC_COHERENCE", "cc", 1);
    ar_pre_case_cleanup(kHeapId);
    ar_parent_init();

    auto& alloc = ar_alloc();

    // Force growth in Small + Large + Huge so at least one data segment is
    // created and its descriptor published.
    void* p_small = uballoc::malloc(64);
    void* p_large = uballoc::malloc(64 * 1024);        // 64KB -> Large
    void* p_huge  = uballoc::malloc(4 * 1024 * 1024);  // 4MB  -> Huge
    assert(p_small && p_large && p_huge);

    // Walk every bracket/directory that P0 owns and probe the coherence.
    bool any_cc = false;
    bool any_ready = false;
    constexpr int kBrackets = ArBackend::DATA_BRACKETS;
    for (int b = 0; b < kBrackets; ++b) {
        uballoc::SegmentDirectory* dir = alloc.backend().segment_directory(0, b);
        if (!dir) continue;
        uint32_t count = dir->count.load(std::memory_order_acquire);
        for (uint32_t s = 0; s < count && s < uballoc::MAX_SEGMENTS; ++s) {
            if (dir->descs[s].ready.load(std::memory_order_acquire) != 1u) continue;
            any_ready = true;
            // CRC must match (same invariant as test_descriptor_carries_coherence).
            uint32_t stored = dir->descs[s].crc32;
            uint32_t actual = dir->descs[s].compute_checksum();
            assert(stored == actual && "ready descriptor CRC must match");
            uint32_t cf = dir->descs[s].coherence_flags;
            if (cf == uballoc::SegmentDescriptor::COHERENCE_CC) any_cc = true;
        }
    }
    assert(any_ready && "at least one ready data segment must exist");

    if (!any_cc) {
        // Fabric degraded CC->NC (Share(Cacheable)- per /sys/bus/ub/ub_feature).
        // This is the Campaign-phase fabric gate. SKIP (not FAIL): the code is
        // correct, the environment just cannot honor CC right now.
        std::cout << "  SKIP: all ready segments are NC (fabric Share(Cacheable)-"
                     " degraded CC->NC). Code-phase coherence_flags correctness is"
                     " covered by test_descriptor_carries_coherence. Re-run on a"
                     " Share(Cacheable)+ fabric to verify real CC creation." << std::endl;
    } else {
        std::cout << "  CC segment confirmed (at least one ready segment has"
                     " coherence_flags=COHERENCE_CC). Asserting real CC creation." << std::endl;
        // Stronger invariant: under UBALLOC_COHERENCE=cc on Share(Cacheable)+ fabric,
        // at least one ready data segment MUST be CC (the create honored the flag).
        // Re-walk and assert each ready segment is CC (not NC) — fabric honored CC.
        for (int b = 0; b < kBrackets; ++b) {
            uballoc::SegmentDirectory* dir = alloc.backend().segment_directory(0, b);
            if (!dir) continue;
            uint32_t count = dir->count.load(std::memory_order_acquire);
            for (uint32_t s = 0; s < count && s < uballoc::MAX_SEGMENTS; ++s) {
                if (dir->descs[s].ready.load(std::memory_order_acquire) != 1u) continue;
                assert(dir->descs[s].coherence_flags == uballoc::SegmentDescriptor::COHERENCE_CC
                       && "Share(Cacheable)+ fabric must honor UBALLOC_COHERENCE=cc -> CC segment");
            }
        }
        std::cout << "  CC-segment real creation: OK" << std::endl;
    }

    uballoc::free(p_huge);
    uballoc::free(p_large);
    uballoc::free(p_small);
    ::unsetenv("UBALLOC_COHERENCE");
    uballoc::reset();
    ar_pre_case_cleanup(kHeapId);
}

// ---- AR24-5: cross-node CC segment + publish/lookup (fabric-gated) ----
//
// Two-node ROLE recipe (mirrors test_malloc_on UBSE 2-node model):
// verifies that a CC segment created on node A is correctly published and
// looked up on node B, and node B's reader sees the CC coherence contract.
// This is AR.md AR-24 (f): interaction with malloc_on/registry/uffd — here
// we exercise the registry (publish/lookup) path on CC segments.
//
// Why two nodes (not fork on one node): the cross-node publish/lookup path
// (P0 creates a segment on node A, P1 on node B looks it up via the shared
// registry) is only meaningful across distinct nodes. Fork on one node leaves
// both processes on the same node, so the segment's provider_node == P1's
// node_index, and the "remote segment" invariant cannot be exercised.
//
// Recipe:
//   P0: malloc CC segment -> write pattern -> publish under a type id
//   P1: lookup_by_type -> assert found -> assert node_index_of(addr) is a
//       remote node (NOT P1's local) -> assert the segment's coherence_flags
//       is CC (via the segment directory walk)
//
// Scope note: AR24-5 verifies the REGISTRY path (publish/lookup) + coherence
// contract on CC segments — AR.md AR-24 (f). It does NOT verify cross-node CC
// data visibility: AR.md AR-24 (b) flags the cacheable cross-node attach
// semantic as a fabric-verified open question, and live cross-node probing on
// Share(Cacheable)+ confirmed that a CC segment borrowed cross-node WITHOUT
// O_SYNC raises SIGBUS on the borrower's first read. CC cross-node data
// visibility requires the application-managed cache maintenance protocol
// (writer cache_writeback, reader cache_invalidate) — AR-25's scope. The
// full cross-node protocol test (cache_invalidate before read) is an AR-25
// Campaign-phase test, not yet implemented (see test_ar25_cache_maintenance.cpp).
//
// Note: AR24 branch has no segment_coherence_of (that is AR25). P1 walks the
// segment directory of the segment's owning rank to read coherence_flags.
// Since P1 does not own the segment (P0 does), P1 reads P0's segment directory
// via the metadata region P1 attaches as a borrower.
//
// Manual 2-node recipe (mirrors test_malloc_on UBSE 2-node):
//   # Node A (writer) — local machine:
//   UBALLOC_ROLE=P0 ./test_ar24_coherence
//   # Node B (reader) — 192.168.231.88:
//   UBALLOC_ROLE=P1 ./test_ar24_coherence
//
// No UBALLOC_ROLE (ctest default) -> SKIP (single node cannot exercise the
// cross-node registry path on a remote segment).
#ifdef UBALLOC_USE_UBSE

namespace {

constexpr const char* kCrossHeap = "ar24-cross";
constexpr uint32_t kCrossTid = 0xA24A;
constexpr int kCrossPollSecs = 120;

std::string cross_marker_name(const char* tag) {
    return uballoc::UBShmProvider::shm_name("ar24-ack", 1, 1) + std::string("-") + tag;
}
void cross_signal(const char* tag) {
    using P = uballoc::UBShmProvider;
    const std::string n = cross_marker_name(tag);
    P::shm_unlink(n);
    auto c = P::shm_try_create(n, P::min_shm_size);
    assert(uballoc::is_ok(c));
    P::shm_close_fd(uballoc::unwrap(c));
}
bool cross_wait(const char* tag) {
    using P = uballoc::UBShmProvider;
    const std::string n = cross_marker_name(tag);
    for (int i = 0; i < kCrossPollSecs; ++i) {
        if (P::shm_exists(n)) return true;
        ::sleep(1);
    }
    return P::shm_exists(n);
}
void cross_clear_marker(const char* tag) {
    uballoc::UBShmProvider::shm_unlink(cross_marker_name(tag));
}

// P0 (writer): creates a CC segment on node A, writes a pattern, publishes.
// Signals "skip" if the fabric degraded CC->NC (no FAIL); signals "published"
// once the CC segment is live for P1 to look up.
void ar24_5_p0_writer() {
    ar_set_heap_id(kCrossHeap);
    ::setenv("UBALLOC_COHERENCE", "cc", 1);
    ar_pre_case_cleanup(kCrossHeap);
    for (const char* tag : {"skip", "published", "done"})
        cross_clear_marker(tag);
    ar_parent_init();

    void* p = uballoc::malloc(256);
    assert(p && "P0 malloc must succeed");

    // Fabric gate: probe coherence by walking P0's own segment directory.
    // (AR24 branch has no segment_coherence_of; walk the directory directly.)
    // Use P0's own rank (bootstrap may assign rank > 0 if a stale peer holds
    // slot 0; rank() reflects the actual claimed rank).
    const int my_rank = ar_alloc().rank();
    uint32_t coh = uballoc::SegmentDescriptor::COHERENCE_NC;
    bool any_ready = false;
    constexpr int kBrackets = ArBackend::DATA_BRACKETS;
    for (int b = 0; b < kBrackets; ++b) {
        uballoc::SegmentDirectory* dir = ar_alloc().backend().segment_directory(my_rank, b);
        if (!dir) continue;
        uint32_t count = dir->count.load(std::memory_order_acquire);
        for (uint32_t s = 0; s < count && s < uballoc::MAX_SEGMENTS; ++s) {
            if (dir->descs[s].ready.load(std::memory_order_acquire) != 1u) continue;
            any_ready = true;
            if (dir->descs[s].coherence_flags == uballoc::SegmentDescriptor::COHERENCE_CC)
                coh = uballoc::SegmentDescriptor::COHERENCE_CC;
        }
    }
    assert(any_ready && "P0: at least one ready segment must exist");

    if (coh != uballoc::SegmentDescriptor::COHERENCE_CC) {
        std::cout << "  [P0] SKIP: all segments NC (fabric Share(Cacheable)- degraded)."
                  << " Cross-node CC registry case needs CC fabric." << std::endl;
        cross_signal("skip");
        uballoc::free(p);
        uballoc::reset();
        ::unsetenv("UBALLOC_COHERENCE");
        ar_pre_case_cleanup(kCrossHeap);
        return;
    }
    std::cout << "  [P0] CC segment confirmed. Writing pattern + publishing..." << std::endl;

    // Write a distinctive pattern.
    unsigned char* bytes = static_cast<unsigned char*>(p);
    for (size_t i = 0; i < 256; ++i) bytes[i] = static_cast<unsigned char>(0x24 | (i & 0x0F));

    // CC mode: writeback so cross-node reader sees the data.
    uballoc::cache_writeback(p, 256);

    assert(uballoc::publish(p, 256, kCrossTid) >= 0);
    cross_signal("published");

    // Wait for P1 to finish reading, then clean up.
    assert(cross_wait("done") && "P1 did not signal done in time");
    uballoc::unpublish_by_type(kCrossTid);
    uballoc::free(p);
    uballoc::reset();
    ::unsetenv("UBALLOC_COHERENCE");
    ar_pre_case_cleanup(kCrossHeap);
    cross_clear_marker("skip");
    cross_clear_marker("published");
    cross_clear_marker("done");
    std::cout << "  [P0] cross-node CC registry: OK" << std::endl;
}

// P1 (reader): runs on a DIFFERENT node (UBALLOC_ROLE=P1 on another machine).
// Looks up P0's publish, verifies the segment is on a remote node, verifies
// its coherence_flags is CC, reads the data.
void ar24_5_p1_reader() {
    ar_set_heap_id(kCrossHeap);
    ::setenv("UBALLOC_COHERENCE", "cc", 1);
    ar_pre_case_cleanup(kCrossHeap);
    ar_parent_init();
    std::cout << "  [P1] reader started, waiting for P0 (publish or skip)..." << std::endl;

    // Poll for EITHER P0's publish OR P0's skip marker (NC fabric -> both skip).
    uballoc::PublishedInfo info{};
    bool found_publish = false;
    bool got_skip = false;
    for (int i = 0; i < kCrossPollSecs && !found_publish && !got_skip; ++i) {
        if (uballoc::UBShmProvider::shm_exists(cross_marker_name("skip"))) {
            got_skip = true; break;
        }
        info = uballoc::lookup_by_type(kCrossTid);
        if (info.address) { found_publish = true; break; }
        ::sleep(1);
    }

    if (got_skip) {
        std::cout << "  [P1] SKIP (P0 reported fabric Share(Cacheable)-)." << std::endl;
        uballoc::reset();
        ::unsetenv("UBALLOC_COHERENCE");
        ar_pre_case_cleanup(kCrossHeap);
        return;  // skip is not a failure
    }
    if (!found_publish) {
        std::cerr << "  [P1] FAIL: P0 publish timeout after " << kCrossPollSecs
                  << "s — P0 did not publish type " << kCrossTid << std::endl;
        cross_signal("done");  // unblock P0 in case it's waiting
        uballoc::reset();
        ::unsetenv("UBALLOC_COHERENCE");
        ar_pre_case_cleanup(kCrossHeap);
        cross_clear_marker("done");
        cross_clear_marker("published");
        cross_clear_marker("skip");
        // Use _exit to avoid C++ destructors that may touch shm.
        _exit(1);
    }

    // P0 published a CC segment. Verify it's on a remote node (not P1's local).
    uint32_t my = uballoc::node_index_local();
    uint32_t backing = uballoc::node_index_of(info.address);
    std::cout << "  [P1] looked up " << info.address << " local=" << my
              << " backing=" << backing << std::endl;
    assert(backing != UINT32_MAX && "backing must be a known node, not FOREIGN");
    assert(backing != my && "cross-node case: segment must be on a REMOTE node, not local");
    std::cout << "  [P1] segment is on remote node " << backing << " (local=" << my << ") — OK" << std::endl;

    // NOTE: AR24-5 does NOT read P0's published data bytes here. AR.md AR-24 (b)
    // flags this as a fabric-semantic open question: "cross-node borrow MUST be
    // O_SYNC holds for NC; for CC it MAY invert". Live cross-node probing on
    // Share(Cacheable)+ fabric confirmed the inversion: a CC segment borrowed
    // cross-node WITHOUT O_SYNC raises SIGBUS on the borrower's first read
    // (the mapping exists — check_remote_segments() in lookup_by_type attached
    // it — but the cacheable cross-node backing faults). CC cross-node data
    // visibility therefore REQUIRES the application-managed cache maintenance
    // protocol (writer cache_writeback, reader cache_invalidate) — which is
    // AR-25's scope, not AR-24's. AR-24 ships the registry path + coherence
    // contract; AR-25 ships the data-visibility protocol. The full cross-node
    // protocol test (cache_invalidate before read) is an AR-25 Campaign-phase
    // test, not yet implemented (see test_ar25_cache_maintenance.cpp).
    //
    // AR24-5 therefore verifies only the registry + coherence-flags contract:
    //   1. lookup_by_type found P0's publish (info.owner_process >= 0)  [done]
    //   2. the segment is on a REMOTE node (backing != local)           [done]
    //   3. the segment's coherence_flags is CC (via P0's metadata)      [below]

    // Verify the segment's coherence_flags is CC. P0 owns the segment, so P1
    // reads P0's segment directory via the attached metadata region. Use
    // info.owner_process (P0's rank) — bootstrap may assign P0 a rank > 0
    // if a stale peer holds slot 0; owner_process reflects the actual rank.
    const int owner_rank = info.owner_process;
    assert(owner_rank >= 0 && "P1: published info must have a valid owner_process");
    bool any_cc = false;
    constexpr int kBrackets = ArBackend::DATA_BRACKETS;
    for (int b = 0; b < kBrackets; ++b) {
        uballoc::SegmentDirectory* dir = ar_alloc().backend().segment_directory(owner_rank, b);
        if (!dir) continue;
        uint32_t count = dir->count.load(std::memory_order_acquire);
        for (uint32_t s = 0; s < count && s < uballoc::MAX_SEGMENTS; ++s) {
            if (dir->descs[s].ready.load(std::memory_order_acquire) != 1u) continue;
            if (dir->descs[s].coherence_flags == uballoc::SegmentDescriptor::COHERENCE_CC)
                any_cc = true;
        }
    }
    assert(any_cc && "P1: P0's published segment must be CC (P0 confirmed CC)");
    std::cout << "  [P1] segment coherence_flags=CC (via P0's metadata) — OK" << std::endl;

    // Read P0's published data with CC cache maintenance.
    // CC mode: invalidate before reading so we get fresh data from PoC.
    uballoc::cache_invalidate(info.address, 256);
    unsigned char* data = static_cast<unsigned char*>(info.address);
    bool data_ok = true;
    for (size_t i = 0; i < 256; ++i) {
        unsigned char expected = static_cast<unsigned char>(0x24 | (i & 0x0F));
        if (data[i] != expected) {
            std::cerr << "  [P1] DATA MISMATCH at offset " << i
                      << ": got 0x" << std::hex << (int)data[i]
                      << " expected 0x" << (int)expected << std::dec << std::endl;
            data_ok = false;
            break;
        }
    }
    assert(data_ok && "P1: P0's published data must match the expected pattern");
    std::cout << "  [P1] data verified (256 bytes, pattern 0x24|idx) — OK" << std::endl;

    cross_signal("done");
    uballoc::reset();
    ::unsetenv("UBALLOC_COHERENCE");
    ar_pre_case_cleanup(kCrossHeap);
    // P1 also clears the marker shms (ar24-ack heap) it created.
    // P0 clears them too, but in a timeout/failure path P1 may exit
    // before P0 reaches its cleanup, leaving markers behind.
    cross_clear_marker("done");
    cross_clear_marker("published");
    cross_clear_marker("skip");
}

}  // anonymous namespace
#endif  // UBALLOC_USE_UBSE

int main() {
    test_posix_equivalence();
    test_descriptor_carries_coherence();
    test_graceful_unrecognized();
    test_cc_segment_real_creation();
#ifdef UBALLOC_USE_UBSE
    // AR24-5 two-node recipe (mirrors test_malloc_on UBSE 2-node):
    //   UBALLOC_ROLE=P0 -> writer on node A (creates CC segment, publishes)
    //   UBALLOC_ROLE=P1 -> reader on node B (looks up, verifies remote + CC)
    //   no UBALLOC_ROLE (ctest default) -> SKIP (single node cannot exercise
    //   the cross-node registry path on a remote segment)
    {
        const char* role = ::getenv("UBALLOC_ROLE");
        const bool is_p1 = role && std::string(role) == "P1";
        const bool is_p0 = role && std::string(role) == "P0";
        if (is_p1) {
            std::cout << "[AR-24] AR24-5 UBSE P1 (reader) recipe..." << std::endl;
            ar24_5_p1_reader();
            // If ar24_5_p1_reader() returns normally (not via _exit), it either
            // skipped (fabric NC, not a failure) or succeeded. A timeout calls
            // _exit(1) internally so this line is never reached on failure.
            std::cout << "\n=== AR-24 coherence P1 passed ===" << std::endl;
            return 0;
        }
        if (is_p0) {
            std::cout << "[AR-24] AR24-5 UBSE P0 (writer) recipe..." << std::endl;
            ar24_5_p0_writer();
            std::cout << "\n=== AR-24 coherence P0 passed ===" << std::endl;
            return 0;
        }
        std::cout << "[AR-24] AR24-5 cross-node CC registry: "
                     "[skip] (set UBALLOC_ROLE=P0/P1 on two nodes to enable)" << std::endl;
    }
#endif

    // Final cleanup so the test leaves no cluster residue.
    // reset() (not soft_reset()): full UBSE teardown — detach_all_regions,
    // release/unmap bootstrap borrow, wait_for_unreferenced — so the
    // subsequent ar_pre_case_cleanup's shm_unlink calls don't hit UBSE
    // 1005 (active mmap on device-backed shm) and leave shms behind.
    // soft_reset() only clears in-memory state; it does NOT detach regions,
    // so daemon still sees active borrows and rejects shm_delete → residue.
    ar_alloc().reset();
    ar_pre_case_cleanup(kHeapId);
    ar_unset_heap_id();

    std::cout << "=== AR-24 coherence tests passed ===" << std::endl;
    return 0;
}
