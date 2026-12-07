// SPDX-License-Identifier: Apache-2.0
//
// AR-25 Code-phase acceptance: Application-managed cache maintenance API
// and protocol.
//
// Per AR.md AR-25:
//   - (a) public API: uballoc_cache_writeback (dc cvac + dsb sy),
//         uballoc_cache_invalidate (dc civac + dsb sy); C mirrors.
//   - (b) safety gate: runtime coherence-attribute check; NC segments
//         rejected (node-killer lesson); explicit API is the only
//         sanctioned path; RECOVER_FLUSH=ON + UBSE refuse-to-compile guard.
//   - (c) protocol contract: writer write->writeback->(release publish),
//         reader (acquire)->invalidate->read; 64B line granularity;
//         invalidate uses dc civac (clean+invalidate), so the caller must
//         not have written to the invalidated range (or any byte sharing a
//         64B cache line with it) to avoid clobbering peer data.
//   - (d) composition with publish/registry flows.
//
// Test goals (Code phase):
//   - POSIX semantics (no-op/passthrough): the API is callable; since POSIX
//     has no NC/CC distinction (every segment is NC), the safety gate rejects
//     calls (returns false). The API does NOT crash and does NOT perform
//     cache instructions on POSIX (no-op).
//   - NC segment rejection: on both POSIX and UBSE-without-Share(CC)
//     (default; segments degrade to NC), writeback/invalidate return false
//     and log the rejection. This is the safety gate — the node-killer
//     lesson means NC segments MUST NOT be flushed.
//   - Safety gate on foreign/NULL pointers: returns false, no crash.
//   - Composition with publish: a published pointer's coherence is queried
//     the same way; publishing does not bypass the gate.
//
// Campaign-phase tests (UBSE two-node CC: write->writeback->peer
// invalidate->read fresh; skip maintenance -> staleness) are fabric-gated
// (require Share(CC)+) and NOT implemented here — same boundary as AR-24
// Campaign phase. Once Share(CC) is enabled, this test set should be
// extended with the two-node protocol-necessity case.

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

static const char* kHeapId = "ar25-cache";

// AR-25 (a)+(b): POSIX equivalence. The cache maintenance API is callable
// on POSIX; POSIX has no NC/CC distinction (every segment is NC), so the
// safety gate rejects writeback/invalidate (returns false). The API does
// NOT crash and does NOT emit cache instructions. This is the POSIX
// "no-op/passthrough" semantic: the call is safe, the gate fires, and no
// hardware cache maintenance is performed.
//
// On UBSE with Share(CC)+ fabric, ub_feature probing now defaults to CC
// (AR-24 (d) commit 7f6cd2d). This test verifies the NC-rejection path, so
// it forces NC via UBALLOC_COHERENCE=nc (overriding the probe). On POSIX
// the env is a no-op (POSIX is always NC regardless), so the test is
// equivalent on both backends.
static void test_posix_equivalence() {
    std::cout << "[AR25-1] POSIX equivalence: API callable, gate rejects NC..." << std::endl;

    ar_set_heap_id(kHeapId);
    ::setenv("UBALLOC_COHERENCE", "nc", 1);  // force NC (override ub_feature probe)
    ar_pre_case_cleanup(kHeapId);
    ar_parent_init();

    // Allocations succeed; these are NC on POSIX (CC is a no-op, see AR-24).
    void* p = uballoc::malloc(256);
    assert(p && "malloc must succeed");
    std::memset(p, 0xA5, 256);

    // C++ API: NC segment -> safety gate rejects (returns false), no crash.
    bool wb = uballoc::cache_writeback(p, 256);
    assert(!wb && "POSIX (NC): cache_writeback must be rejected by safety gate");

    bool inv = uballoc::cache_invalidate(p, 256);
    assert(!inv && "POSIX (NC): cache_invalidate must be rejected by safety gate");

    // C API mirror: same behavior.
    bool c_wb = uballoc_cache_writeback(p, 256);
    assert(!c_wb && "C API: cache_writeback must be rejected on POSIX NC");
    bool c_inv = uballoc_cache_invalidate(p, 256);
    assert(!c_inv && "C API: cache_invalidate must be rejected on POSIX NC");

    // Data is unchanged after the (rejected) calls — no corruption.
    for (size_t i = 0; i < 256; ++i) {
        assert(static_cast<unsigned char*>(p)[i] == 0xA5);
    }

    uballoc::free(p);
    uballoc::reset();
    ar_pre_case_cleanup(kHeapId);
    std::cout << "  POSIX equivalence: OK" << std::endl;
}

// AR-25 (b): NC segment rejection on the default heap. Whether on POSIX
// (always NC) or UBSE-forced-NC (UBALLOC_COHERENCE=nc overrides the
// ub_feature Share(CC)+ probe, see AR-24 (d) commit 7f6cd2d), the heap's
// segments are NC. The safety gate MUST reject writeback/invalidate on
// them. This is the node-killer lesson: flushing NC cross-node segments
// is unsafe and unnecessary.
static void test_nc_segment_rejected() {
    std::cout << "[AR25-2] NC segment rejection (default heap, no UBALLOC_COHERENCE=cc)..." << std::endl;

    ar_set_heap_id(kHeapId);
    // Force NC: overrides the ub_feature Share(CC)+ probe on UBSE.
    ::setenv("UBALLOC_COHERENCE", "nc", 1);
    ar_pre_case_cleanup(kHeapId);
    ar_parent_init();

    // Cover all three brackets: Small, Large, Huge.
    struct Case { const char* name; size_t size; };
    Case cases[] = {
        {"Small", 64},
        {"Large", 64 * 1024},        // 64KB -> Large bracket
        {"Huge",  4 * 1024 * 1024},  // 4MB  -> Huge bracket
    };

    for (const auto& c : cases) {
        void* p = uballoc::malloc(c.size);
        assert(p && "malloc must succeed");
        std::memset(p, 0x5A, c.size);

        bool wb = uballoc::cache_writeback(p, c.size);
        assert(!wb && "NC segment: cache_writeback must be rejected");
        bool inv = uballoc::cache_invalidate(p, c.size);
        assert(!inv && "NC segment: cache_invalidate must be rejected");

        // C API parity.
        assert(!uballoc_cache_writeback(p, c.size));
        assert(!uballoc_cache_invalidate(p, c.size));

        // Data unchanged.
        for (size_t i = 0; i < c.size; ++i) {
            assert(static_cast<unsigned char*>(p)[i] == 0x5A);
        }

        uballoc::free(p);
        std::cout << "  " << c.name << " (" << c.size << "B): rejected OK" << std::endl;
    }

    uballoc::reset();
    ar_pre_case_cleanup(kHeapId);
    std::cout << "  NC segment rejection: OK" << std::endl;
}

// AR-25 (b): safety gate on degenerate inputs — NULL, zero-len, foreign
// pointer, uninitialized. Must return false without crashing.
static void test_safety_gate_degenerate() {
    std::cout << "[AR25-3] safety gate: NULL/zero/foreign/uninitialized..." << std::endl;

    ar_set_heap_id(kHeapId);
    ar_pre_case_cleanup(kHeapId);
    ar_parent_init();

    // NULL pointer.
    assert(!uballoc::cache_writeback(nullptr, 256));
    assert(!uballoc::cache_invalidate(nullptr, 256));
    assert(!uballoc_cache_writeback(nullptr, 256));
    assert(!uballoc_cache_invalidate(nullptr, 256));

    // Zero length (valid pointer, len=0).
    void* p = uballoc::malloc(64);
    assert(p);
    assert(!uballoc::cache_writeback(p, 0));
    assert(!uballoc::cache_invalidate(p, 0));
    uballoc::free(p);

    // Foreign (stack) pointer — not a uballoc allocation.
    int stack_var = 42;
    assert(!uballoc::cache_writeback(&stack_var, sizeof(stack_var)));
    assert(!uballoc::cache_invalidate(&stack_var, sizeof(stack_var)));

    // Uninitialized: after reset(), the allocator is uninitialized; calls
    // must return false (no crash, no dangling access).
    uballoc::reset();
    assert(!uballoc::cache_writeback(p, 64));
    assert(!uballoc::cache_invalidate(p, 64));

    ar_pre_case_cleanup(kHeapId);
    std::cout << "  safety gate (degenerate inputs): OK" << std::endl;
}

// AR-25 (d): composition with publish/registry. A published pointer is
// still subject to the safety gate — publishing does not bypass coherence
// checks. The publisher's segment coherence is what matters, not the
// publish state.
static void test_composition_with_publish() {
    std::cout << "[AR25-4] composition with publish/registry..." << std::endl;

    ar_set_heap_id(kHeapId);
    // Force NC: this test verifies the gate fires on published NC segments.
    // On UBSE Share(CC)+ fabrics the default is now CC (AR-24 (d) commit
    // 7f6cd2d), so unsetenv alone would NOT give NC. Force it explicitly.
    ::setenv("UBALLOC_COHERENCE", "nc", 1);
    ar_pre_case_cleanup(kHeapId);
    ar_parent_init();

    // Publish a pointer; the segment is NC (default), so writeback on the
    // published pointer is rejected. publish/lookup does not change the
    // coherence contract.
    constexpr uint32_t kTid = 700;
    void* p = uballoc::malloc(256);
    assert(p && "malloc must succeed");
    assert(uballoc::publish(p, 256, kTid) >= 0 && "publish must succeed");

    // The pointer is published and lookups can find it.
    uballoc::PublishedInfo info = uballoc::lookup_by_type(kTid);
    assert(info.owner_process >= 0 && "published pointer must be findable");
    assert(info.address == p);

    // Safety gate still fires: published pointer is on an NC segment.
    assert(!uballoc::cache_writeback(p, 256));
    assert(!uballoc::cache_invalidate(p, 256));

    // Unpublish and free; the gate continues to fire (still NC).
    assert(uballoc::unpublish_by_type(kTid));
    assert(!uballoc::cache_writeback(p, 256));
    uballoc::free(p);

    uballoc::reset();
    ar_pre_case_cleanup(kHeapId);
    std::cout << "  composition with publish: OK" << std::endl;
}

int main() {
    test_posix_equivalence();
    test_nc_segment_rejected();
    test_safety_gate_degenerate();
    test_composition_with_publish();

    std::cout << "=== AR-25 cache maintenance tests passed ===" << std::endl;
    return 0;
}
