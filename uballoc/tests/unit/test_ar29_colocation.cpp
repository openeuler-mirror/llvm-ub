#include <uballoc.hpp>
#include <iostream>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
#include <sys/wait.h>
#include <vector>

constexpr uint32_t TYPE_BASE = 4000;

int main(int argc, char** argv) {
    int n_local = 8;
    int expected_total = 0;
    if (argc > 1) n_local = std::atoi(argv[1]);
    if (argc > 2) expected_total = std::atoi(argv[2]);

    uballoc::init();
    if (!uballoc::is_initialized()) {
        std::cerr << "Parent init failed" << std::endl;
        return 1;
    }
    int parent_rank = uballoc::rank();
    int total = (expected_total > 0) ? expected_total : uballoc::total_processes();
    std::cout << "Parent rank=" << parent_rank << " total=" << uballoc::total_processes()
              << " expected=" << total << std::endl;

    uint32_t parent_tid = TYPE_BASE + static_cast<uint32_t>(parent_rank);
    void* parent_p = uballoc::malloc(128, parent_tid);
    if (!parent_p) { std::cerr << "Parent malloc failed" << std::endl; return 1; }
    std::memset(parent_p, static_cast<int>(parent_rank & 0xFF), 128);

    // pipes[i][0]: parent reads child rank
    // exit_pipe[0]: child reads exit signal from parent
    int pipes[32][2];
    for (int i = 0; i < n_local; ++i) pipe(pipes[i]);
    int exit_pipe[2];
    pipe(exit_pipe);

    std::vector<pid_t> child_pids;
    std::vector<int> child_ranks;

    for (int i = 1; i < n_local; ++i) {
        pid_t pid = fork();
        if (pid == 0) {
            for (int j = 0; j < n_local; ++j) close(pipes[j][0]);
            close(exit_pipe[1]);
            auto& alloc = uballoc::get_global_allocator<uballoc::DistributedShmBackend<>>();
            bool inited = false;
            for (int retry = 0; retry < 5 && !inited; ++retry) {
                alloc.soft_reset();
                alloc.init();
                inited = alloc.is_initialized();
                if (!inited) ::usleep(200000);
            }
            if (!inited) { std::cerr << "Child " << i << " init failed" << std::endl; _exit(1); }
            int my_rank = alloc.rank();
            uint32_t tid = TYPE_BASE + static_cast<uint32_t>(my_rank);
            void* p = uballoc::malloc(128, tid);
            if (!p) { _exit(1); }
            std::memset(p, static_cast<int>(my_rank & 0xFF), 128);
            write(pipes[i][1], &my_rank, sizeof(my_rank));
            close(pipes[i][1]);
            // Wait for parent's exit signal, then leave immediately.
            // Do NOT call finalize()/reset() — it triggers detach_all_regions
            // which munmaps shared segments that the parent and siblings are
            // still using (UBSE borrows are per-node, not per-process).
            // _exit() skips C++ destructors; UBSE auto-cleanup handles
            // the node-level borrow release on process exit.
            char c;
            read(exit_pipe[0], &c, 1);
            close(exit_pipe[0]);
            _exit(0);
        }
        child_pids.push_back(pid);
        close(pipes[i][1]);
        int child_rank = -1;
        read(pipes[i][0], &child_rank, sizeof(child_rank));
        close(pipes[i][0]);
        child_ranks.push_back(child_rank);
        std::cout << "  Child rank=" << child_rank << std::endl;
    }
    close(exit_pipe[0]);

    std::cout << "  Looking up " << total << " ranks..." << std::endl;
    int found = 0;
    for (int r = 0; r < total; ++r) {
        if (r == parent_rank) continue;
        uint32_t tid = TYPE_BASE + static_cast<uint32_t>(r);
        auto info = uballoc::lookup_by_type_blocking(tid, 10000);
        if (info.owner_process >= 0) {
            found++;
            std::cout << "  Found rank=" << r << " owner=" << info.owner_process
                      << " ptr=" << info.address << std::endl;
        } else {
            std::cerr << "  FAIL: rank=" << r << " not found" << std::endl;
        }
    }
    std::cout << "  Found " << found << "/" << (total - 1) << " peers" << std::endl;

    // Signal all children to exit immediately (no more sleep).
    for (size_t i = 1; i < child_pids.size() + 1; ++i) {
        char c = 'X';
        write(exit_pipe[1], &c, 1);
    }
    close(exit_pipe[1]);

    for (pid_t pid : child_pids) { int s; waitpid(pid, &s, 0); }
    uballoc::free(parent_p);
    _exit((found == total - 1) ? 0 : 1);
}
