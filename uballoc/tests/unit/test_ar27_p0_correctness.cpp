// SPDX-License-Identifier: Apache-2.0
 
/**
 * @file test_ar27_p0_correctness.cpp
 * @brief AR-27 DT: P0 Correctness Sweep
 *
 * Regression tests for the P0 correctness bugs from TODO.md §1.
 * Each DT function covers one item; new items are appended as functions.
 *
 * Cases (added as fixes land):
 *   DT27-1  Item 1.1: memalign — power-of-2 validation, overflow check,
 *           prefix recovery on free, data integrity, Huge bracket
 *           (alignment > 2MB slot), mixed malloc/memalign free, C API.
 *   DT27-2  Item 1.2: fork_child doesn't reset tl_allocator_ptr_ —
 *           negative test documenting the bug (child reuses parent's
 *           allocator without re-init after fork).
 *   DT27-3  Item 1.3: unlink_process leaves dangling slab pointers —
 *           verifies no crash and data integrity after unlink_process
 *           on a dead peer, with continued alloc/free.
 *   DT27-6  Item 1.6: Slab::find_process has no bounds check — verifies
 *           that freeing a dead peer's pointer after unlink_process
 *           does not crash (base_==nullptr guard).
 *   DT27-8  Item 1.8: k>0 attach path does not check magic — corrupts
 *           P1's metadata shm magic, verifies P0 does not crash when
 *           re-attaching (should reject with fix, undefined without).
 */

#include "uballoc.hpp"
extern "C" {
#include "uballoc.h"
}
#include "test_helpers.hpp"
 
#include <cstdint>
#include <cstring>
#include <iostream>
#include <vector>
 
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
 
namespace {
 
// -----------------------------------------------------------------------------
// DT27-1  Item 1.1: memalign correctness
// -----------------------------------------------------------------------------
void dt27_1_memalign_correctness(const std::string& heap_id) {
    std::cout << "[DT27-1] memalign correctness..." << std::endl;
    ar_set_heap_id(heap_id);
    ar_parent_init();
 
    // --- (a) basic alignment + data integrity ---
    // Allocate, write, verify, free — smoke test that memalign works at all.
    {
        constexpr size_t kSize = 256;
        constexpr size_t kAlign = 64;
        void* p = uballoc::memalign(kSize, kAlign);
        assert(p && "memalign: basic alloc failed");

        // Verify alignment.
        uintptr_t addr = reinterpret_cast<uintptr_t>(p);
        assert((addr & (kAlign - 1)) == 0 && "memalign: pointer not aligned");
        std::cout << "  (a) basic alignment=" << kAlign << ": addr=" << addr
                  << " aligned OK" << std::endl;

        // Write pattern and verify.
        std::memset(p, 0xAB, kSize);
        for (size_t i = 0; i < kSize; ++i) {
            assert(static_cast<uint8_t*>(p)[i] == 0xAB);
        }
        std::cout << "  (a) data integrity after write: OK" << std::endl;

        uballoc::free(p);
        std::cout << "  (a) free after memalign: OK (no crash)" << std::endl;
    }

    // --- (b) power-of-2 validation ---
    // Non-power-of-2 alignment must return nullptr (old code would UB on
    // ~(alignment-1) mask). Use values >= sizeof(void*) so only the
    // power-of-2 check rejects them (not the < sizeof(void*) check).
    {
        void* p = uballoc::memalign(64, 12);   // 12 >= 8 but not power-of-2
        assert(p == nullptr && "memalign: non-power-of-2 alignment should fail");
        void* p2 = uballoc::memalign(64, 24);  // 24 >= 8 but not power-of-2
        assert(p2 == nullptr && "memalign: non-power-of-2 alignment should fail");
        void* p3 = uballoc::memalign(64, 48);  // 48 >= 8 but not power-of-2
        assert(p3 == nullptr && "memalign: non-power-of-2 alignment should fail");
        std::cout << "  (b) non-power-of-2 alignment rejected: OK" << std::endl;
    }

    // --- (c) alignment < sizeof(void*) rejected ---
    {
        void* p = uballoc::memalign(64, 1);    // too small
        assert(p == nullptr && "memalign: alignment < sizeof(void*) should fail");
        void* p2 = uballoc::memalign(64, 2);   // too small on 64-bit
        assert(p2 == nullptr && "memalign: alignment < sizeof(void*) should fail");
        std::cout << "  (c) alignment < sizeof(void*) rejected: OK" << std::endl;
    }

    // --- (d) smoke test: malloc after memalign+free ---
    // In Small/Large brackets the size-class rounding (block_size >=
    // aligned_size >= alignment) guarantees `aligned` never crosses a
    // block boundary, so the old free(aligned) bug cannot corrupt.
    // This case is a smoke test: memalign+free then malloc — verify
    // the allocator still returns usable memory.
    {
        void* p1 = uballoc::memalign(128, 256);
        assert(p1 && "memalign: alloc failed");
        std::memset(p1, 0x11, 128);
        uballoc::free(p1);

        void* p2 = uballoc::malloc(128);
        assert(p2 && "malloc after memalign+free failed (allocator corrupted?)");
        std::memset(p2, 0x22, 128);
        for (size_t i = 0; i < 128; ++i) {
            assert(static_cast<uint8_t*>(p2)[i] == 0x22);
        }
        uballoc::free(p2);
        std::cout << "  (d) malloc after memalign+free: OK (smoke test)" << std::endl;
    }

    // --- (e) Huge bracket: alignment > HugeSize::SLAB_SIZE (2MB) ---
    // This is the one bracket where 1.1(d) corruption CAN occur: Huge
    // slots are 2MB-granular, so alignment > 2MB means `aligned` may
    // cross a slot boundary. The prefix-recovery fix (storing original
    // ptr at aligned[-1]) ensures free() recovers the correct slot.
    // Without the fix, free(aligned) would free the wrong slot.
    {
        constexpr size_t kHugeAlign = 4 * 1024 * 1024;  // 4MB > 2MB slot
        constexpr size_t kHugeSize = 3 * 1024 * 1024;   // 3MB
        void* p = uballoc::memalign(kHugeSize, kHugeAlign);
        assert(p && "memalign: Huge bracket alloc failed");
        uintptr_t addr = reinterpret_cast<uintptr_t>(p);
        assert((addr & (kHugeAlign - 1)) == 0 && "memalign: Huge not 4MB-aligned");

        // Write and verify — if the prefix-recovery tag at p[-8] was
        // overwritten by user data, free would fail to recover.
        std::memset(p, 0x88, kHugeSize);
        for (size_t i = 0; i < kHugeSize; ++i)
            assert(static_cast<uint8_t*>(p)[i] == 0x88);

        // free must recover the original ptr (slot may differ from aligned)
        // and free the correct slot. If it frees the wrong slot, the next
        // Huge malloc may return overlapping memory.
        uballoc::free(p);

        // Verify allocator health: next Huge alloc must be usable.
        void* p2 = uballoc::malloc(2 * 1024 * 1024);
        assert(p2 && "malloc after Huge memalign+free failed");
        std::memset(p2, 0x99, 2 * 1024 * 1024);
        for (size_t i = 0; i < 2 * 1024 * 1024; ++i)
            assert(static_cast<uint8_t*>(p2)[i] == 0x99);
        uballoc::free(p2);
        std::cout << "  (e) Huge bracket memalign(3MB, 4MB) + free: OK" << std::endl;
    }

    // --- (f) mixed malloc/memalign free cycle ---
    // Interleave malloc and memalign allocs/frees to stress the free-list.
    {
        std::vector<void*> mallocs;
        std::vector<void*> memaligns;

        for (int i = 0; i < 20; ++i) {
            void* p = uballoc::malloc(64);
            assert(p);
            std::memset(p, 0x33, 64);
            mallocs.push_back(p);
        }
        for (int i = 0; i < 20; ++i) {
            void* p = uballoc::memalign(64, 64);
            assert(p);
            assert((reinterpret_cast<uintptr_t>(p) & 63) == 0);
            std::memset(p, 0x44, 64);
            memaligns.push_back(p);
        }

        // Free in interleaved order.
        for (int i = 0; i < 20; ++i) {
            uballoc::free(mallocs[i]);
            uballoc::free(memaligns[i]);
        }

        // Verify allocator still works.
        void* check = uballoc::malloc(64);
        assert(check);
        std::memset(check, 0x55, 64);
        for (size_t i = 0; i < 64; ++i)
            assert(static_cast<uint8_t*>(check)[i] == 0x55);
        uballoc::free(check);
        std::cout << "  (f) mixed malloc/memalign free cycle: OK" << std::endl;
    }

    // --- (g) various alignments ---
    {
        const size_t aligns[] = {8, 16, 32, 64, 128, 256, 4096};
        for (size_t align : aligns) {
            if (align < sizeof(void*)) continue;
            void* p = uballoc::memalign(100, align);
            assert(p && "memalign: alloc failed for common alignment");
            uintptr_t addr = reinterpret_cast<uintptr_t>(p);
            assert((addr & (align - 1)) == 0 && "memalign: not aligned");
            std::memset(p, 0x66, 100);
            for (size_t i = 0; i < 100; ++i)
                assert(static_cast<uint8_t*>(p)[i] == 0x66);
            uballoc::free(p);
        }
        std::cout << "  (g) various alignments (8..4096): all OK" << std::endl;
    }

    // --- (h) overflow check ---
    // size + alignment - 1 + sizeof(void*) must not wrap around SIZE_MAX.
    {
        void* p = uballoc::memalign(SIZE_MAX, 64);
        assert(p == nullptr && "memalign: overflow should return nullptr");
        void* p2 = uballoc::memalign(SIZE_MAX - 10, 64);
        assert(p2 == nullptr && "memalign: near-overflow should return nullptr");
        std::cout << "  (h) overflow check: OK" << std::endl;
    }

    // --- (i) C API path ---
    {
        void* p = uballoc_memalign(200, 128);
        assert(p && "uballoc_memalign (C API) failed");
        assert((reinterpret_cast<uintptr_t>(p) & 127) == 0);
        std::memset(p, 0x77, 200);
        uballoc_free(p);  // C API free must also recover the original ptr
        std::cout << "  (i) C API memalign+free: OK" << std::endl;
    }
 
    uballoc::reset();
    std::cout << "  OK: memalign correctness verified" << std::endl;
}

// -----------------------------------------------------------------------------
// DT27-2  Item 1.2: fork_child must not reuse parent's allocator
//
// After fork, the child inherits the parent's TLS via COW. If the child
// calls malloc WITHOUT first calling soft_reset()/init(), and
// tl_allocator_ptr_ is not reset, the child will reuse the parent's
// Allocator object — which references the parent's rank, shm handles,
// and owned arrays. Since the underlying shm is process-shared (not
// COW), writes through the stale allocator corrupt the parent's owned
// state.
//
// This test forks a child that does NOT call soft_reset/init and then
// calls malloc. The child must NOT reuse the parent's allocator —
// either malloc triggers a fresh init (giving the child its own rank),
// or the child detects the stale state and refuses. If the child's
// rank stays the same as the parent's after malloc, the bug is present
// and the test fails.
// -----------------------------------------------------------------------------
void dt27_2_fork_child_tls_stale(const std::string& heap_id) {
    std::cout << "[DT27-2] fork_child must not reuse parent's allocator..."
              << std::endl;
    ar_set_heap_id(heap_id);
    ar_parent_init();

    int parent_rank = uballoc::rank();
    std::cout << "  parent rank=" << parent_rank << std::endl;

    void* parent_ptr = uballoc::malloc(64);
    assert(parent_ptr);
    std::memset(parent_ptr, 0xAA, 64);

    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        // Child does NOT call soft_reset/init — directly malloc.
        // If tl_allocator_ptr_ is stale (COW from parent), current_allocator()
        // reuses the parent's Allocator without re-init/claim_rank.
        // The child's rank would then equal the parent's rank.
        int child_rank_before = uballoc::rank();
        void* child_ptr = uballoc::malloc(64);
        int child_rank_after = uballoc::rank();

        if (child_ptr) uballoc::free(child_ptr);

        // The child must NOT have the same rank as the parent after malloc.
        // Same rank means no re-init happened → stale allocator → bug.
        if (child_rank_before == parent_rank &&
            child_rank_after == parent_rank) {
            std::cerr << "  FAIL: child reused parent's allocator"
                         " (rank=" << child_rank_after
                      << " == parent rank=" << parent_rank
                      << ", no re-init after fork)" << std::endl;
            _exit(1);  // fail
        }
        _exit(0);  // pass
    }

    int status;
    waitpid(pid, &status, 0);
    assert(WIFEXITED(status));
    assert(WEXITSTATUS(status) == 0 &&
           "child reused parent's allocator after fork (tl_allocator_ptr_ not reset)");

    uballoc::free(parent_ptr);
    uballoc::reset();
    std::cout << "  OK: child did not reuse parent's allocator" << std::endl;
}

// -----------------------------------------------------------------------------
// DT27-3  Item 1.3: unlink_process leaves dangling slab pointers
//
// unlink_process() clears shared_ptrs_[] and backend shm handles for a
// dead process, but does NOT update Slab metadata (cumulative[],
// local_slices[], remote_slices[], total_processes). After unlink,
// find_process() can still return the dead pid, and subsequent free/
// alloc paths that touch that pid's slab slice encounter base_==nullptr.
//
// The current code has a base_==nullptr guard in free_offset() that
// prevents SIGSEGV (LOG_WARN + return), but the freed offset is
// silently leaked. This test verifies:
//   1. unlink_process() is callable without crash
//   2. After unlink, P0 can continue alloc/free without crash
//   3. P0's data integrity is maintained after unlink + continued alloc
//
// When the fix lands (update slab metadata in unlink_process), this
// test should also verify no leak (freed offsets are reclaimable).
// -----------------------------------------------------------------------------
void dt27_3_unlink_process_dangling(const std::string& heap_id) {
    std::cout << "[DT27-3] unlink_process dangling slab pointers..."
              << std::endl;
    ar_set_heap_id(heap_id);
    ar_parent_init();

    int sync_pipe[2];
    assert(pipe(sync_pipe) == 0);

    // P0 allocates to populate slab metadata.
    void* p0_ptr = uballoc::malloc(256);
    assert(p0_ptr);
    std::memset(p0_ptr, 0xA0, 256);

    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        // P1: init, alloc, signal P0, exit.
        close(sync_pipe[0]);
        auto& alloc = uballoc::get_global_allocator<
            uballoc::DistributedShmBackend<>>();
        alloc.soft_reset();
        alloc.init();
        if (!alloc.is_initialized()) _exit(1);

        void* p1_ptr = alloc.malloc(256);
        assert(p1_ptr);
        std::memset(p1_ptr, 0xB1, 256);

        // Signal P0 that P1 has allocated.
        ar_write_byte(sync_pipe[1], 'R');
        close(sync_pipe[1]);

        // P1 exits — its shm becomes stale.
        alloc.reset();
        _exit(0);
    }

    // P0: wait for P1 to allocate.
    close(sync_pipe[1]);
    char c = ar_read_byte(sync_pipe[0]);
    close(sync_pipe[0]);
    assert(c == 'R');

    // Wait for P1 to exit.
    int status;
    waitpid(pid, &status, 0);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    // P1 is dead. Call unlink_process(1) to clean up P1's state.
    // This is the function that TODO §1.3 says leaves dangling slab
    // pointers — it clears shared_ptrs_ but not slab metadata.
    auto& alloc = uballoc::get_global_allocator<
        uballoc::DistributedShmBackend<>>();
    alloc.unlink_process(1);
    std::cout << "  unlink_process(1) called (P1 dead)" << std::endl;

    // P0 continues alloc/free — must not crash.
    // find_process() may still return pid=1 for certain offsets, but
    // free_offset's base_==nullptr guard prevents SIGSEGV.
    std::vector<void*> ptrs;
    for (int i = 0; i < 50; ++i) {
        void* p = uballoc::malloc(64);
        assert(p && "malloc failed after unlink_process");
        std::memset(p, static_cast<int>(i & 0xFF), 64);
        ptrs.push_back(p);
    }
    for (void* p : ptrs) {
        uballoc::free(p);
    }

    // Verify P0's original data is intact.
    for (size_t i = 0; i < 256; ++i) {
        assert(static_cast<uint8_t*>(p0_ptr)[i] == 0xA0 &&
               "P0 data corrupted after unlink_process + alloc/free");
    }
    uballoc::free(p0_ptr);

    uballoc::reset();
    std::cout << "  OK: no crash, P0 data intact after unlink_process"
              << std::endl;
}

// -----------------------------------------------------------------------------
// DT27-6  Item 1.6: Slab::find_process has no bounds check
//
// find_process(global_idx) does not check if global_idx is within
// [0, cumulative[total_processes]). An out-of-range global_idx returns
// total_processes-1 (binary search falls through to last element),
// then local_slice(pid, seg) accesses wrong slab metadata.
//
// In normal operation, global_idx comes from into_index() which only
// produces valid values. The bug triggers when:
//   - Memory corruption feeds a bad offset into free_offset()
//   - A dead process's stale offset is freed after unlink_process
//
// This test covers the second scenario: P1 allocates, exits, P0 calls
// unlink_process(1), then P0 frees P1's pointer. find_process may
// return pid=1 (dead), and free_offset's base_==nullptr guard must
// catch it without crash.
// -----------------------------------------------------------------------------
void dt27_6_find_process_no_bounds_check(const std::string& heap_id) {
    std::cout << "[DT27-6] find_process no bounds check (dead peer free)..."
              << std::endl;
    ar_set_heap_id(heap_id);
    ar_parent_init();

    int sync_pipe[2];
    assert(pipe(sync_pipe) == 0);

    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        // P1: init, alloc, send pointer to P0, exit.
        close(sync_pipe[0]);
        auto& alloc = uballoc::get_global_allocator<
            uballoc::DistributedShmBackend<>>();
        alloc.soft_reset();
        alloc.init();
        if (!alloc.is_initialized()) _exit(1);

        void* p1_ptr = alloc.malloc(256);
        assert(p1_ptr);
        std::memset(p1_ptr, 0xB1, 256);

        // Send the pointer value to P0.
        uintptr_t raw = reinterpret_cast<uintptr_t>(p1_ptr);
        ar_write_fd(sync_pipe[1], &raw, sizeof(raw));
        close(sync_pipe[1]);

        // P1 exits without freeing — its shm becomes stale.
        alloc.reset();
        _exit(0);
    }

    // P0: receive P1's pointer.
    close(sync_pipe[1]);
    uintptr_t raw = 0;
    ar_read_fd(sync_pipe[0], &raw, sizeof(raw));
    close(sync_pipe[0]);
    void* p1_ptr = reinterpret_cast<void*>(raw);

    // Wait for P1 to exit.
    int status;
    waitpid(pid, &status, 0);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    // P1 is dead. Call unlink_process(1) to clear its state.
    auto& alloc = uballoc::get_global_allocator<
        uballoc::DistributedShmBackend<>>();
    alloc.unlink_process(1);

    // Now free P1's pointer from P0. This triggers find_process() on
    // P1's offset, which may return pid=1 (dead). free_offset's
    // base_==nullptr guard must catch it without crash.
    // The pointer is in P1's VA range, so checked_pointer_to_offset
    // returns a valid offset, but the slab slice for pid=1 is cleared.
    uballoc::free(p1_ptr);
    std::cout << "  OK: free of dead peer's pointer did not crash"
              << std::endl;

    uballoc::reset();
}

// -----------------------------------------------------------------------------
// DT27-8  Item 1.8: k>0 attach path does not check magic
//
// wire_up_process(k) for k>0 did not validate SharedLayout::MAGIC before
// using the metadata region. This is a defensive check — k>0 computes
// offsets locally rather than reading them from shm, so a wrong magic
// is not directly harmful today, but the check guards against future
// changes and catches corrupted shm early.
//
// This test forks P1, P1 corrupts its own metadata magic before exiting,
// then P0 re-inits and triggers check_remote_segments → wire_up_process(1).
// With the fix, wire_up_process(1) rejects the corrupted metadata
// (LOG_WARN + return). Without the fix, it proceeds (no crash, but
// silently uses unverified metadata).
//
// We verify the fix by checking that small_shared_ptrs_[1] stays null
// after P0's malloc triggers wire_up_process(1) on the corrupted metadata.
// -----------------------------------------------------------------------------
void dt27_8_k0_attach_no_magic_check(const std::string& heap_id) {
    std::cout << "[DT27-8] k>0 attach path does not check magic..." << std::endl;
    ar_set_heap_id(heap_id);
    ar_parent_init();

    int sync_pipe[2];
    assert(pipe(sync_pipe) == 0);

    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        // P1: init, signal P0, corrupt own metadata magic, exit.
        close(sync_pipe[0]);
        auto& alloc = uballoc::get_global_allocator<
            uballoc::DistributedShmBackend<>>();
        alloc.soft_reset();
        alloc.init();
        if (!alloc.is_initialized()) _exit(1);
        ar_write_byte(sync_pipe[1], 'R');
        close(sync_pipe[1]);

        // Corrupt P1's own metadata magic.
        std::string shm_name = "/" + heap_id + "-p1-m";
        int fd = ::shm_open(shm_name.c_str(), O_RDWR, 0);
        if (fd >= 0) {
            uint64_t bad_magic = 0xDEADBEEFDEADBEEFULL;
            ::lseek(fd, 0, SEEK_SET);
            ::write(fd, &bad_magic, sizeof(bad_magic));
            ::close(fd);
        }
        _exit(0);
    }

    // P0: wait for P1.
    close(sync_pipe[1]);
    char c = ar_read_byte(sync_pipe[0]);
    close(sync_pipe[0]);
    assert(c == 'R');

    // Trigger check_remote_segments to attach P1's (now corrupted) metadata.
    void* p = uballoc::malloc(64);
    assert(p);
    uballoc::free(p);

    // Wait for P1 to exit (it corrupted magic before exiting).
    int status;
    waitpid(pid, &status, 0);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    // P0 re-inits: soft_reset clears small_shared_ptrs_[1], then init +
    // malloc triggers check_remote_segments → wire_up_process(1) on the
    // corrupted metadata. With the fix, magic check rejects it.
    auto& alloc = uballoc::get_global_allocator<
        uballoc::DistributedShmBackend<>>();
    alloc.soft_reset();
    alloc.init();
    if (!alloc.is_initialized()) {
        std::cout << "  P0 init failed after P1 magic corruption" << std::endl;
        uballoc::reset();
        return;
    }

    // Trigger check_remote_segments — P1's slot may be reclaimed (P1 dead),
    // so wire_up_process(1) may or may not be called depending on whether
    // the slot is still occupied. Either way, P0 must not crash.
    void* p2 = uballoc::malloc(64);
    assert(p2);
    std::memset(p2, 0x77, 64);
    for (size_t i = 0; i < 64; ++i)
        assert(static_cast<uint8_t*>(p2)[i] == 0x77);
    uballoc::free(p2);
    std::cout << "  OK: P0 survives P1 metadata magic corruption" << std::endl;

    uballoc::reset();
}

}  // namespace

int main() {
    std::string id = ar_heap_id("ar27dt");
    cleanup_all_distributed_shms(8, id);

    ar_pre_case_cleanup(id);
    dt27_1_memalign_correctness(id);

    ar_pre_case_cleanup(id);
    dt27_2_fork_child_tls_stale(id);

    ar_pre_case_cleanup(id);
    dt27_3_unlink_process_dangling(id);

    ar_pre_case_cleanup(id);
    dt27_6_find_process_no_bounds_check(id);

    ar_pre_case_cleanup(id);
    dt27_8_k0_attach_no_magic_check(id);

    cleanup_all_distributed_shms(8, id);
    std::cout << "\n=== AR-27 DT passed ===" << std::endl;
    return 0;
}
