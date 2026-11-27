// SPDX-License-Identifier: Apache-2.0
 
/**
 * @file test_ar23_cleanup_hygiene.cpp
 * @brief AR-23 DT: Shm Cleanup & Test-Hygiene Hardening
 *
 * Verifies the listing-based cleanup_all_distributed_shms() actually
 * leaves zero shm residue under the heap's prefix — the core AR-23
 * contract (test goal: "repeated suite runs → /dev/shm and cluster 0
 * residue: 3.1GB/run leak → 0").
 *
 * The old blind-grid cleanup only probed (max_procs x 4 classes x 8
 * slabs) names per heap; it could not reach slabs beyond s7, missed
 * heap-level shms (bootstrap), and on UBSE issued ~2k daemon RPCs per
 * suite run for nonexistent names. The listing-based path enumerates
 * the actual live set via shm_list_with_prefix and unlinks exactly
 * those.
 *
 * Cases:
 *   DT23-1 R1: listing-based cleanup leaves zero residue under heap prefix
 *              (bootstrap + data segments across all brackets + s0/s1/s8+
 *               indices all cleaned)
 *   DT23-2 R2: heap_shm_prefix matches the naming convention used by
 *              shm_name/bootstrap_shm_name (every name a test can create
 *              starts with the prefix, so cleanup never misses one)
 *   DT23-3 R3: cleanup is idempotent — running it twice on an already-clean
 *              heap is a no-op (no error, no spurious unlink)
 *   DT23-4 R4: cleanup does not touch other heaps' shms (prefix isolation)
 *   DT23-5 R5: repeated alloc/cleanup cycles leave zero residue each round
 *              (the "3.1GB/run leak → 0" contract)
 */
 
#include "uballoc.hpp"
#include "test_helpers.hpp"
 
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>
 
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
 
namespace {
 
using ShmProvider = uballoc::DistributedShmBackend<>::ShmProvider;
 
// Count live shms under a heap's prefix. Uses the same listing path
// the cleanup function itself uses — if cleanup missed any, this count
// will be nonzero.
size_t count_shms_under_prefix(const std::string& heap_id) {
    ShmProvider::provider_init();
    auto names = ShmProvider::shm_list_with_prefix(
        ShmProvider::heap_shm_prefix(heap_id));
    // bootstrap_shm_name is not under heap_shm_prefix on POSIX
    // ("/<heap>-bootstrap" starts with "/<heap>-" so it IS under the
    // prefix; but on UBSE "ub-<heap>-bootstrap" also starts with
    // "ub-<heap>-"). Verify it is counted so cleanup does not miss it.
    return names.size();
}

 
// -----------------------------------------------------------------------------
// DT23-1 R1: listing-based cleanup leaves zero residue under heap prefix
// -----------------------------------------------------------------------------
void dt23_1_cleanup_leaves_zero_residue(const std::string& heap_id) {
    std::cout << "[DT23-1] cleanup leaves zero residue under heap prefix..."
              << std::endl;
    ar_set_heap_id(heap_id);
    ar_parent_init();
 
    // Allocate across all three brackets and trigger multi-segment growth
    // (s0, s1, and s8+ — the old blind grid could not reach s8+).
    std::vector<void*> ptrs;
 
    // Small bracket: fill several slabs to force segment growth.
    for (int i = 0; i < 1000; ++i) {
        void* p = uballoc::malloc(64);
        assert(p);
        ptrs.push_back(p);
    }
    // Large bracket.
    for (int i = 0; i < 20; ++i) {
        void* p = uballoc::malloc(20000);
        assert(p);
        ptrs.push_back(p);
    }
    // Huge bracket.
    for (int i = 0; i < 3; ++i) {
        void* p = uballoc::malloc(4 * 1024 * 1024);
        assert(p);
        ptrs.push_back(p);
    }
 
    // Verify shms actually exist under the prefix before cleanup.
    size_t before = count_shms_under_prefix(heap_id);
    assert(before > 0 && "expected shms to exist after allocations");
    // The bootstrap shm must also be under the prefix (so cleanup catches it).
    assert(ShmProvider::shm_exists(ShmProvider::bootstrap_shm_name(heap_id)));
    std::cout << "  before cleanup: " << before << " shms under prefix"
              << std::endl;
 
    // Free all allocations.
    for (void* p : ptrs) uballoc::free(p);
    ptrs.clear();
 
    // Reset (destructs backend, but reset() keeps shm objects on UBSE).
    uballoc::reset();
 
    // Now run the AR-23 listing-based cleanup.
    cleanup_all_distributed_shms(8, heap_id);
 
    // Verify zero residue under the heap's prefix.
    // UBSE's shm_unlink is asynchronous: the daemon frees the shm in the
    // background, so an immediate shm_list_with_prefix may still see names
    // that were just unlinked. Poll for up to 10s (daemon typically clears
    // within 1-2s on an idle cluster). POSIX is synchronous, so this is a
    // no-op there (first iteration already returns 0).
    size_t after = 0;
    for (int poll = 0; poll < 100; ++poll) {
        after = count_shms_under_prefix(heap_id);
        if (after == 0) break;
        ::usleep(100000);  // 100ms
    }
    if (after != 0) {
        std::cerr << "  FAIL: " << after << " shms remain under prefix '"
                  << ShmProvider::heap_shm_prefix(heap_id) << "':" << std::endl;
        auto names = ShmProvider::shm_list_with_prefix(
            ShmProvider::heap_shm_prefix(heap_id));
        for (const auto& n : names) {
            std::cerr << "    " << n << std::endl;
        }
        assert(after == 0 && "cleanup left residue under heap prefix");
    }
    // Bootstrap shm must also be gone.
    assert(!ShmProvider::shm_exists(
        ShmProvider::bootstrap_shm_name(heap_id)));
    std::cout << "  after cleanup: 0 shms under prefix (bootstrap gone)"
              << std::endl;
    std::cout << "  OK: zero residue under heap prefix" << std::endl;
}
 
// -----------------------------------------------------------------------------
// DT23-2 R2: heap_shm_prefix matches shm_name/bootstrap_shm_name convention
// -----------------------------------------------------------------------------
void dt23_2_prefix_covers_all_names(const std::string& heap_id) {
    std::cout << "[DT23-2] heap_shm_prefix covers all shm_name conventions..."
              << std::endl;
    std::string prefix = ShmProvider::heap_shm_prefix(heap_id);
 
    // Every name shm_name() can produce must start with the prefix.
    // Test representative cases: each bracket, s0 and s8+ (the old grid's
    // blind spot).
    std::vector<std::string> names;
    for (int rank = 0; rank < 2; ++rank) {
        names.push_back(ShmProvider::shm_name(heap_id, rank, 0, 0));    // -m
        names.push_back(ShmProvider::shm_name(heap_id, rank, 1, 0));    // -ds s0
        names.push_back(ShmProvider::shm_name(heap_id, rank, 1, 1));    // -ds s1
        names.push_back(ShmProvider::shm_name(heap_id, rank, 1, 8));    // -ds s8+
        names.push_back(ShmProvider::shm_name(heap_id, rank, 2, 0));    // -dl
        names.push_back(ShmProvider::shm_name(heap_id, rank, 3, 0));    // -dh
    }
    names.push_back(ShmProvider::bootstrap_shm_name(heap_id));
 
    for (const auto& nm : names) {
        bool covered = (nm.find(prefix) == 0);
        std::cout << "    " << nm << " → " << (covered ? "covered" : "MISSED")
                  << std::endl;
        assert(covered && "heap_shm_prefix does not cover this shm_name");
    }
    std::cout << "  OK: prefix covers all name conventions (incl. s8+ and bootstrap)"
              << std::endl;
}
 
// -----------------------------------------------------------------------------
// DT23-3 R3: cleanup is idempotent (twice on clean heap = no-op)
// -----------------------------------------------------------------------------
void dt23_3_cleanup_idempotent(const std::string& heap_id) {
    std::cout << "[DT23-3] cleanup is idempotent on already-clean heap..."
              << std::endl;
 
    // Pre-clean to guarantee a clean baseline.
    cleanup_all_distributed_shms(8, heap_id);
    assert(count_shms_under_prefix(heap_id) == 0);
 
    // Second cleanup: must not error or leave spurious state.
    cleanup_all_distributed_shms(8, heap_id);
    assert(count_shms_under_prefix(heap_id) == 0);
 
    // Third for good measure.
    cleanup_all_distributed_shms(8, heap_id);
    assert(count_shms_under_prefix(heap_id) == 0);
 
    std::cout << "  OK: 3× cleanup on clean heap, zero residue throughout"
              << std::endl;
}
 
// -----------------------------------------------------------------------------
// DT23-4 R4: cleanup does not touch other heaps' shms (prefix isolation)
// -----------------------------------------------------------------------------
void dt23_4_prefix_isolation(const std::string& heap_a,
                              const std::string& heap_b) {
    std::cout << "[DT23-4] cleanup does not touch other heaps' shms..."
              << std::endl;
 
    // Clean both first.
    cleanup_all_distributed_shms(8, heap_a);
    cleanup_all_distributed_shms(8, heap_b);
 
    // Create a shm under heap_b.
    ShmProvider::provider_init();
    std::string name_b = ShmProvider::shm_name(heap_b, 0, 1, 0);
    auto c = ShmProvider::shm_create(name_b, ShmProvider::min_shm_size > 0
                                              ? ShmProvider::min_shm_size
                                              : 4096);
    if (uballoc::is_ok(c)) {
        auto h = uballoc::unwrap(c);
        (void)h;  // fd owned by provider; close below
        assert(ShmProvider::shm_exists(name_b));
        std::cout << "  created sentinel shm under heap_b: " << name_b
                  << std::endl;
        ShmProvider::shm_close_fd(h);
 
        // Cleanup heap_a — must NOT reduce heap_b's shm count or remove
        // name_b from the live listing.
        auto list_b_before = ShmProvider::shm_list_with_prefix(
            ShmProvider::heap_shm_prefix(heap_b));
        bool found_before = false;
        for (const auto& nm : list_b_before) if (nm == name_b) found_before = true;
        assert(found_before && "sentinel not in heap_b listing before");
 
        cleanup_all_distributed_shms(8, heap_a);
 
        auto list_b_after = ShmProvider::shm_list_with_prefix(
            ShmProvider::heap_shm_prefix(heap_b));
        bool found_after = false;
        for (const auto& nm : list_b_after) if (nm == name_b) found_after = true;
        assert(found_after &&
               "cleanup of heap_a deleted heap_b's shm (prefix isolation broken)");
        assert(list_b_after.size() == list_b_before.size() &&
               "heap_a cleanup changed heap_b's shm count");
        std::cout << "  heap_b sentinel survived heap_a cleanup ("
                  << list_b_before.size() << " shms unchanged)" << std::endl;
 
        // Cleanup heap_b — sentinel must be gone from the listing.
        // On UBSE this requires the daemon to process the detach; retry
        // a few times to let the async cleanup settle.
        for (int retry = 0; retry < 5; ++retry) {
            cleanup_all_distributed_shms(8, heap_b);
            auto list_b_final = ShmProvider::shm_list_with_prefix(
                ShmProvider::heap_shm_prefix(heap_b));
            if (list_b_final.empty()) {
                std::cout << "  heap_b cleaned by its own cleanup (retry "
                          << retry << ")" << std::endl;
                break;
            }
            if (retry == 4) {
                std::cerr << "  FAIL: heap_b still has " << list_b_final.size()
                          << " shms after 5 cleanups" << std::endl;
                for (const auto& nm : list_b_final)
                    std::cerr << "    " << nm << std::endl;
                assert(false && "heap_b cleanup failed after 5 retries");
            }
        }
    } else {
        // shm_create may fail if the provider requires init first (UBSE).
        // Fall back to a fork-based approach: child initializes heap_b,
        // allocates, exits; parent verifies heap_b shm survives heap_a cleanup.
        auto& err = std::get<uballoc::Error>(c);
        std::cout << "  shm_create without init returned '"
                  << err.to_string() << "', using fork-based sentinel"
                  << std::endl;
        ar_set_heap_id(heap_b);
        pid_t pid = fork();
        assert(pid >= 0);
        if (pid == 0) {
            ar_parent_init();
            void* p = uballoc::malloc(64);
            assert(p);
            uballoc::free(p);
            uballoc::finalize();
            _exit(0);
        }
        int st;
        waitpid(pid, &st, 0);
        check_child(st);
 
        // heap_b should have residual shms (finalize cleans own, but
        // bootstrap may persist). If b_count == 0, finalize cleaned
        // everything and we have no sentinel to protect — the isolation
        // check cannot prove anything. Report and skip.
        size_t b_count = count_shms_under_prefix(heap_b);
        std::cout << "  heap_b has " << b_count << " shms after child exit"
                  << std::endl;

        if (b_count == 0) {
            std::cout << "  [skip] heap_b has no residual shms — "
                      << "isolation check not meaningful without a sentinel"
                      << std::endl;
            std::cout << "  OK: prefix isolation (skipped, no sentinel)" << std::endl;
            return;
        }

        // Cleanup heap_a — must not reduce heap_b's count.
        cleanup_all_distributed_shms(8, heap_a);
        size_t b_count_after = count_shms_under_prefix(heap_b);
        assert(b_count_after == b_count &&
               "heap_a cleanup touched heap_b's shms (prefix isolation broken)");
        std::cout << "  heap_b count unchanged after heap_a cleanup ("
                  << b_count << " → " << b_count_after << ")" << std::endl;

        // Cleanup heap_b.
        cleanup_all_distributed_shms(8, heap_b);
        assert(count_shms_under_prefix(heap_b) == 0);
        std::cout << "  heap_b cleaned by its own cleanup" << std::endl;
    }
 
    std::cout << "  OK: prefix isolation verified" << std::endl;
}
 
// -----------------------------------------------------------------------------
// DT23-5 R5: repeated alloc/cleanup cycles leave zero residue each round
//            (the "3.1GB/run leak → 0" contract)
// -----------------------------------------------------------------------------
void dt23_5_repeated_cycles_zero_residue(const std::string& heap_id) {
    std::cout << "[DT23-5] repeated alloc/cleanup cycles leave zero residue..."
              << std::endl;
    constexpr int kRounds = 5;
 
    for (int round = 0; round < kRounds; ++round) {
        ar_set_heap_id(heap_id);
        ar_parent_init();
 
        // Allocate across brackets.
        std::vector<void*> ptrs;
        for (int i = 0; i < 100; ++i) ptrs.push_back(uballoc::malloc(64));
        for (int i = 0; i < 5; ++i)  ptrs.push_back(uballoc::malloc(20000));
        void* huge = uballoc::malloc(4 * 1024 * 1024);
        assert(huge);
        ptrs.push_back(huge);
 
        // Verify shms exist.
        assert(count_shms_under_prefix(heap_id) > 0);
 
        // Free + reset + cleanup.
        for (void* p : ptrs) uballoc::free(p);
        uballoc::reset();
        cleanup_all_distributed_shms(8, heap_id);
 
        // Zero residue this round.
        size_t residue = count_shms_under_prefix(heap_id);
        if (residue != 0) {
            std::cerr << "  FAIL round " << round << ": " << residue
                      << " shms leaked" << std::endl;
            assert(residue == 0 && "round leaked residue");
        }
        std::cout << "  round " << round << ": 0 residue" << std::endl;
    }
 
    std::cout << "  OK: " << kRounds << " rounds, zero residue each round"
              << std::endl;
}
 
}  // namespace
 
int main() {
    std::string id = ar_heap_id("ar23dt");
    cleanup_all_distributed_shms(8, id);
 
    ar_pre_case_cleanup(id);
    dt23_2_prefix_covers_all_names(id);
    ar_pre_case_cleanup(id);
    dt23_3_cleanup_idempotent(id);
    ar_pre_case_cleanup(id);
    dt23_1_cleanup_leaves_zero_residue(id);
    ar_pre_case_cleanup(id);
    // Derive a unique second heap name from id to support parallel runs
    // (AR_HEAP_ID). Using a fixed name like "ar23other" would cause
    // concurrent test_ar23 instances to collide. (PR #24 P3)
    std::string other = id + "_other";
    dt23_4_prefix_isolation(id, other);
    ar_pre_case_cleanup(id);
    dt23_4_prefix_isolation(other, id);  // reverse roles
    cleanup_all_distributed_shms(8, other);
    ar_pre_case_cleanup(id);

    // DT23-4 real-prefix-relationship pair (PR #24 P2): two heap ids where
    // one is a strict prefix of the other (e.g. "foo" vs "foo-bar").
    // shm_list_with_prefix() does a bare strncmp, so cleanup of the short
    // id would also unlink the long id's shms — only the grammar filter in
    // cleanup_all_distributed_shms (heap_shm_is_valid_name) prevents it.
    // The names are derived from id to stay unique across parallel runs.
    std::string pfx_short = id + "pfx";
    std::string pfx_long  = id + "pfx-sub";  // pfx_short is a strict prefix
    dt23_4_prefix_isolation(pfx_short, pfx_long);
    ar_pre_case_cleanup(pfx_short);
    dt23_4_prefix_isolation(pfx_long, pfx_short);  // reverse roles
    cleanup_all_distributed_shms(8, pfx_short);
    cleanup_all_distributed_shms(8, pfx_long);
    ar_pre_case_cleanup(id);

    dt23_5_repeated_cycles_zero_residue(id);
 
    cleanup_all_distributed_shms(8, id);
    std::cout << "\n=== AR-23 DT passed ===" << std::endl;
    return 0;
}
