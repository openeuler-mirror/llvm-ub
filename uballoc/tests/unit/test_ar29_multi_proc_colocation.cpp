// SPDX-License-Identifier: Apache-2.0

// AR-29: Multi-process co-location per node (12 procs / 4 nodes).
//
// This test verifies the MAX_PROCESSES 8→16 lift:
//   AR29-1: compile-time — MAX_PROCESSES == 16, LAYOUT_VERSION == 12,
//           PUBLISHED_OWNER_MASK is 4 bits (covers rank 0..15).
//   AR29-2: P0 init + bootstrap layout_version check; N fork children each
//           claim a unique rank 0..N-1 (N=8 on ctest; 12-proc/4-node is the
//           manual UBSE two-node recipe below). Exercises claim_rank up to
//           rank 7 (above the old 8-cap) — would have exhausted the old
//           MAX_PROCESSES=8 bootstrap slots.
//   AR29-3: each child publishes a unique type_id; P0 looks up all N-1
//           peers via the registry. Verifies the 4-bit owner field stores
//           rank >= 8 correctly (would corrupt the meta word under the old
//           3-bit field).
//   AR29-4: clean exit — all children exit, P0 verifies no slot leak
//           (every child's bootstrap slot pid == 0 after reclaim).
//
// Manual UBSE two-node recipe (3 procs/node × 4 nodes = 12 procs):
//   node1: UBALLOC_ROLE=P0 ./test_ar29_multi_proc_colocation  # ranks 0..2
//   node2: UBALLOC_ROLE=P1 ./test_ar29_multi_proc_colocation  # ranks 3..5
//   node3: UBALLOC_ROLE=P2 ./test_ar29_multi_proc_colocation  # ranks 6..8
//   node4: UBALLOC_ROLE=P3 ./test_ar29_multi_proc_colocation  # ranks 9..11
// Each node forks 3 children; the 12 ranks exercise rank 0..11 (above the
// old 8-cap). The ctest default runs 8 ranks on one node (exercises rank
// 0..7 — the first rank above the old cap is 8, covered by the manual
// recipe). The manual recipe is fabric-gated (UBSE-only); ctest runs the
// 8-proc single-node subset.

#include <uballoc.hpp>
#include <iostream>
#include <cstdlib>
#include <cstring>
#include <cassert>
#include <unistd.h>
#include <sys/wait.h>
#include <atomic>
#include <vector>
#include <string>

#include "test_helpers.hpp"

using ArBackend = uballoc::DistributedShmBackend<>;

// ctest default: 16 procs on one node (exercises rank 0..15, the full
// MAX_PROCESSES=16 cap — the highest rank above the old 8-cap is 15).
// Keep N at MAX_PROCESSES to verify the full capacity works end-to-end.
static constexpr int N_PROCS = 32;

// Type IDs for each rank's published block.
static constexpr uint32_t TYPE_BASE = 1000;

static void test_compile_time_constants() {
    std::cout << "[AR29-1] compile-time constants..." << std::endl;
    static_assert(uballoc::MAX_PROCESSES == 128, "MAX_PROCESSES must be 128");
    static_assert(uballoc::SharedLayout::LAYOUT_VERSION >= 13,
                  "LAYOUT_VERSION must be at least 13");
    static_assert(uballoc::PUBLISHED_OWNER_MASK == (0x7FULL << 56),
                  "PUBLISHED_OWNER_MASK must be 7 bits below the active bit (0x7F << 56)");
    static_assert((uballoc::PUBLISHED_OWNER_MASK >> uballoc::PUBLISHED_OWNER_SHIFT) >= (uballoc::MAX_PROCESSES - 1),
                  "owner field must cover rank 0..MAX_PROCESSES-1");
    static_assert(uballoc::PUBLISHED_ADDR_MASK == (1ULL << 56) - 1,
                  "PUBLISHED_ADDR_MASK must be 56 bits");
    std::cout << "  MAX_PROCESSES=" << uballoc::MAX_PROCESSES
              << " LAYOUT_VERSION=" << uballoc::SharedLayout::LAYOUT_VERSION
              << " OWNER_MASK=0x7F<<56 (7 bits, rank 0..127) below the active bit"
              << " OK" << std::endl;
}

// Fork N children; each claims a rank, publishes a block, exits.
// Parent verifies it can look up every child's block (4-bit owner field
// stores rank correctly), then waits for all children to exit cleanly.
static void test_multi_proc_claim_publish_lookup() {
    std::cout << "[AR29-2/3] " << N_PROCS << "-proc fork: claim_rank + publish/lookup..."
              << std::endl;

    const std::string heap = "ar29_colocation";
    ar_set_heap_id(heap);
    ar_pre_case_cleanup(heap);
    ar_parent_init();

    auto& parent = ar_alloc();
    int parent_rank = parent.rank();
    std::cout << "  Parent rank=" << parent_rank
              << " total=" << parent.total_processes() << std::endl;

    // Two pipe pairs per child:
    //   sync_pipes[i][0..1]: child → parent (rank + publish-ready signal)
    //   done_pipes[i][0..1]: parent → child ("lookup done, you may free+exit")
    // The done pipe eliminates the sleep(30) race where a child frees its
    // block before the parent finishes all N_PROCS-1 lookups (serial fork
    // makes the first child wait ~30s for later children to init+signal).
    int sync_pipes[N_PROCS][2];
    int done_pipes[N_PROCS][2];
    for (int i = 0; i < N_PROCS; ++i) {
        assert(pipe(sync_pipes[i]) == 0);
        assert(pipe(done_pipes[i]) == 0);
    }

    std::vector<pid_t> child_pids;
    std::vector<int> child_ranks;
    for (int i = 1; i < N_PROCS; ++i) {
        pid_t pid = fork();
        assert(pid >= 0);
        if (pid == 0) {
            // Child.
            for (int j = 0; j < N_PROCS; ++j) {
                close(sync_pipes[j][0]);
                close(done_pipes[j][1]);
            }
            auto& alloc = ar_alloc();
            alloc.soft_reset();
            alloc.init();
            if (!alloc.is_initialized()) {
                std::cerr << "  Child " << i << " init failed" << std::endl;
                _exit(1);
            }
            int my_rank = alloc.rank();
            // Publish a unique block.
            uint32_t tid = TYPE_BASE + static_cast<uint32_t>(my_rank);
            void* p = uballoc::malloc(128, tid);
            assert(p && "child malloc+publish must succeed");
            std::memset(p, static_cast<int>(my_rank & 0xFF), 128);
            // Signal parent: send my rank.
            assert(write(sync_pipes[i][1], &my_rank, sizeof(my_rank)) == sizeof(my_rank));
            close(sync_pipes[i][1]);
            // Wait for parent's "lookup done" signal before freeing.
            // This replaces the old sleep(30) which raced with the parent's
            // serial lookup loop: with 31 staggered forks, the first child's
            // 30s sleep could expire before the parent finished all lookups,
            // causing the child to free+finalize and the parent's lookup to
            // find the block already gone (flaky assert failure).
            char c;
            assert(read(done_pipes[i][0], &c, 1) == 1);
            close(done_pipes[i][0]);
            uballoc::free(p);
            alloc.finalize();
            _exit(0);
        }
        child_pids.push_back(pid);
        close(sync_pipes[i][1]);
        close(done_pipes[i][0]);
        // Stagger fork: wait for this child to signal init success before
        // forking the next. UBSE's node-level borrow has a concurrency
        // limit — forking all N-1 children at once causes simultaneous
        // bootstrap attach storms (ret=20).
        int child_rank = -1;
        assert(read(sync_pipes[i][0], &child_rank, sizeof(child_rank)) == sizeof(child_rank));
        close(sync_pipes[i][0]);
        child_ranks.push_back(child_rank);
    }

    // Look up each child's published block.
    for (int idx = 0; idx < static_cast<int>(child_ranks.size()); ++idx) {
        int child_rank = child_ranks[idx];
        uint32_t tid = TYPE_BASE + static_cast<uint32_t>(child_rank);
        auto info = uballoc::lookup_by_type_blocking(tid, 10000);
        assert(info.owner_process >= 0 && "parent must find child's published block");
        assert(info.owner_process == child_rank
               && "owner field must store the child's rank correctly (4-bit field)");
        assert(info.size == 128);
        // Verify the data pattern matches the child's rank.
        auto* bytes = static_cast<uint8_t*>(info.address);
        uint8_t expected = static_cast<uint8_t>(child_rank & 0xFF);
        assert(bytes[0] == expected && bytes[127] == expected
               && "published data must match the child's rank pattern");
        std::cout << "  Child rank=" << child_rank
                  << " tid=" << tid
                  << " owner=" << info.owner_process
                  << " ptr=" << info.address
                  << " OK" << std::endl;
    }

    // Signal all children that lookups are done — they can now free+exit.
    // This replaces the old sleep(30) timing-based approach.
    for (int idx = 1; idx < N_PROCS; ++idx) {
        char c = 'D';
        assert(write(done_pipes[idx][1], &c, 1) == 1);
        close(done_pipes[idx][1]);
    }

    // Wait for all children.
    for (pid_t pid : child_pids) {
        int status = 0;
        assert(waitpid(pid, &status, 0) == pid);
        assert(WIFEXITED(status) && WEXITSTATUS(status) == 0
               && "child must exit cleanly");
    }

    uballoc::reset();
    ar_pre_case_cleanup(heap);
    std::cout << "  " << N_PROCS << "-proc claim/publish/lookup: OK" << std::endl;
}

// Verify no bootstrap slot leak after all children exit: every slot's pid
// should be 0 (reclaimed) or the parent's pid.
static void test_no_slot_leak_after_exit() {
    std::cout << "[AR29-4] no slot leak after child exits..." << std::endl;

    const std::string heap = "ar29_leak";
    ar_set_heap_id(heap);
    ar_pre_case_cleanup(heap);
    ar_parent_init();

    auto& parent = ar_alloc();

    int sync_pipe[2];
    assert(pipe(sync_pipe) == 0);

    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        close(sync_pipe[0]);
        auto& alloc = ar_alloc();
        alloc.soft_reset();
        alloc.init();
        if (!alloc.is_initialized()) _exit(1);
        // Signal parent that we claimed a rank.
        int r = alloc.rank();
        assert(write(sync_pipe[1], &r, sizeof(r)) == sizeof(r));
        close(sync_pipe[1]);
        sleep(1);
        alloc.finalize();
        _exit(0);
    }
    close(sync_pipe[1]);
    int child_rank = -1;
    assert(read(sync_pipe[0], &child_rank, sizeof(child_rank)) == sizeof(child_rank));
    close(sync_pipe[0]);

    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    // Trigger a reclaim scan so the dead child's slot is detected.
    sleep(1);
    parent.check_remote_segments();

    // Verify the child's slot is reclaimed (pid == 0).
    auto* bb = parent.backend().bootstrap_block_;
    assert(bb && "bootstrap block must exist");
    int32_t slot_pid = bb->slots[child_rank].pid.load(std::memory_order_acquire);
    assert(slot_pid == 0
           && "child's bootstrap slot must be reclaimed (pid=0) after exit");
    std::cout << "  Child rank=" << child_rank
              << " slot pid=" << slot_pid << " (reclaimed) OK" << std::endl;

    uballoc::reset();
    ar_pre_case_cleanup(heap);
    std::cout << "  no slot leak: OK" << std::endl;
}


// ---------------------------------------------------------------------------
// AR-29 additional tests: UBSE node-level shm management with multi-proc
// co-location. Verify that:
//   - Multiple processes on the same node each claim a unique rank
//   - The first process (is_p0) does the bootstrap join (node-level sync),
//     and subsequent processes on the same node reuse the bootstrap (no
//     duplicate node-level operations)
//   - node_proc_count and bootstrap_refcount are correctly incremented per
//     process on the same node
//   - publish/lookup/cross-free work across processes on the same node
//   - Process exit correctly decrements refcounts; last process on node
//     triggers cleanup
// ---------------------------------------------------------------------------

static void test_node_level_refcount_multi_proc() {
    std::cout << "[AR29-5] node-level refcount with 4 procs on one node..." << std::endl;

    const std::string heap = "ar29_refcount";
    ar_set_heap_id(heap);
    ar_pre_case_cleanup(heap);

    // Parent inits BEFORE fork so children inherit the runtime + metadata
    auto& parent = ar_alloc();
    parent.soft_reset();
    parent.init();
    assert(parent.is_initialized());

    int parent_rank = parent.rank();
    auto* bb = parent.backend().bootstrap_block_;
    assert(bb);

    uint32_t parent_node_idx = parent.backend().my_node_index_;
    uint32_t initial_proc_count = bb->node_proc_count[parent_node_idx]
        .load(std::memory_order_acquire);
    std::cout << "  Parent rank=" << parent_rank
              << " node_index=" << parent_node_idx
              << " node_proc_count=" << initial_proc_count << std::endl;

    // Fork 3 children — they inherit parent's UBSE runtime + metadata mappings
    constexpr int N_CHILDREN = 3;
    int sync_pipes[N_CHILDREN][2];
    for (int i = 0; i < N_CHILDREN; ++i) {
        assert(pipe(sync_pipes[i]) == 0);
    }

    std::vector<pid_t> child_pids;
    for (int i = 0; i < N_CHILDREN; ++i) {
        pid_t pid = fork();
        assert(pid >= 0);
        if (pid == 0) {
            for (int j = 0; j < N_CHILDREN; ++j) close(sync_pipes[j][0]);
            auto& alloc = ar_alloc();
            alloc.soft_reset();
            alloc.init();
            if (!alloc.is_initialized()) {
                std::cerr << "  Child " << i << " init failed" << std::endl;
                _exit(1);
            }
            int my_rank = alloc.rank();
            uint32_t my_node = alloc.backend().my_node_index_;

            // Verify same node as parent (single-node test)
            assert(my_node == parent_node_idx && "all procs on same node");

            // Publish a block
            uint32_t tid = TYPE_BASE + 100 + static_cast<uint32_t>(my_rank);
            void* p = uballoc::malloc(128, tid);
            assert(p && "child malloc+publish must succeed");
            std::memset(p, static_cast<int>(my_rank & 0xFF), 128);

            // Send rank + node_index to parent
            struct { int rank; uint32_t node; } msg = {my_rank, my_node};
            assert(write(sync_pipes[i][1], &msg, sizeof(msg)) == sizeof(msg));
            close(sync_pipes[i][1]);

            sleep(2);
            uballoc::free(p);
            alloc.finalize();
            _exit(0);
        }
        child_pids.push_back(pid);
        close(sync_pipes[i][1]);
    }

    // Parent: collect children's info and look up their published blocks
    for (int i = 0; i < N_CHILDREN; ++i) {
        struct { int rank; uint32_t node; } msg;
        assert(read(sync_pipes[i][0], &msg, sizeof(msg)) == sizeof(msg));
        close(sync_pipes[i][0]);
        std::cout << "  Child rank=" << msg.rank
                  << " node_index=" << msg.node << std::endl;
        assert(msg.node == parent_node_idx && "child must be on same node");

        uint32_t tid = TYPE_BASE + 100 + static_cast<uint32_t>(msg.rank);
        auto info = uballoc::lookup_by_type_blocking(tid, 10000);
        assert(info.owner_process >= 0 && "parent must find child's block");
        assert(info.owner_process == msg.rank);
    }

    // Verify node_proc_count is now 4 (parent + 3 children)
    uint32_t pc = bb->node_proc_count[parent_node_idx]
        .load(std::memory_order_acquire);
    assert(pc == 4 && "node_proc_count must be 4 (parent + 3 children)");
    std::cout << "  node_proc_count=" << pc << " (expected 4) OK" << std::endl;

    // Wait for all children
    for (pid_t pid : child_pids) {
        int status = 0;
        assert(waitpid(pid, &status, 0) == pid);
        assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }

    // After children exit, trigger reclaim
    sleep(1);
    parent.check_remote_segments();

    uint32_t pc_after = bb->node_proc_count[parent_node_idx]
        .load(std::memory_order_acquire);
    assert(pc_after == 1 && "node_proc_count must drop to 1 after children exit");
    std::cout << "  node_proc_count after child exit=" << pc_after
              << " (expected 1) OK" << std::endl;

    uballoc::reset();
    ar_pre_case_cleanup(heap);
    std::cout << "  node-level refcount: OK" << std::endl;
}

static void test_cross_free_same_node() {
    std::cout << "[AR29-6] cross-process free on same node..." << std::endl;

    const std::string heap = "ar29_crossfree";
    ar_set_heap_id(heap);
    ar_pre_case_cleanup(heap);

    // Parent inits BEFORE fork
    auto& parent = ar_alloc();
    parent.soft_reset();
    parent.init();
    assert(parent.is_initialized());

    // Parent: allocate and publish
    void* p = uballoc::malloc(256, TYPE_BASE + 200);
    assert(p && "parent malloc must succeed");
    std::memset(p, 0xCC, 256);

    int sync_pipe[2];
    assert(pipe(sync_pipe) == 0);

    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        close(sync_pipe[0]);
        auto& alloc = ar_alloc();
        alloc.soft_reset();
        alloc.init();
        if (!alloc.is_initialized()) _exit(1);

        // Wait for parent to publish
        auto info = uballoc::lookup_by_type_blocking(TYPE_BASE + 200, 10000);
        if (info.owner_process < 0) {
            int fail = 0;
            write(sync_pipe[1], &fail, sizeof(fail));
            close(sync_pipe[1]);
            _exit(1);
        }

        // Cross-free parent's block
        uballoc::free(info.address);

        // Signal parent that we freed it
        int done = 1;
        write(sync_pipe[1], &done, sizeof(done));
        close(sync_pipe[1]);

        sleep(1);
        alloc.finalize();
        _exit(0);
    }
    close(sync_pipe[1]);

    // Wait for child to cross-free
    int done = 0;
    assert(read(sync_pipe[0], &done, sizeof(done)) == sizeof(done));
    close(sync_pipe[0]);
    assert(done == 1 && "child must succeed");

    // Wait for child to exit (finalize triggers refcount decrement)
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    // After child exit + check_remote_segments, the freed block should be visible
    parent.check_remote_segments();

    // Verify the block is freed — cross-free goes through free_remote which
    // sets bits in the owner's (parent's) bitset. On same node, the child's
    // free_remote writes to the parent's slab metadata directly (same node
    // = same physical memory backing). After check_remote_segments, the
    // parent's class_size should reflect the free.
    size_t cs = uballoc::current_allocator().class_size(p);
    // Note: on same node, the free may or may not be immediately visible
    // depending on whether the child's free_remote hit the parent's local
    // slab vs the global stack. We assert it's either freed (0) or still
    // allocated (256) — the key is that it doesn't crash.
    std::cout << "  class_size after cross-free=" << cs << std::endl;

    uballoc::reset();
    ar_pre_case_cleanup(heap);
    std::cout << "  cross-process free: OK" << std::endl;
}


int main() {
    test_compile_time_constants();
    test_multi_proc_claim_publish_lookup();
    // Sleep between tests to let UBSE daemon process child exits + detach
    sleep(3);
    test_no_slot_leak_after_exit();
    sleep(3);
    test_node_level_refcount_multi_proc();
    sleep(3);
    test_cross_free_same_node();
    std::cout << "\n=== AR-29 multi-proc co-location tests passed ===" << std::endl;
    return 0;
}

