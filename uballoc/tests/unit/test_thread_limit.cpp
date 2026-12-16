// SPDX-License-Identifier: Apache-2.0

// A process has MAX_NUM_CORES thread slots. Thread ids are not reused, so
// the limit counts every thread that has used uballoc in the process, one
// after another as well as at the same time. Using every slot must work;
// the next thread must stop the process with a message that names the limit.

#include "uballoc.hpp"
#include "test_helpers.hpp"

#include <cerrno>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>

#include <fcntl.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

static constexpr const char* HEAP_ID = "thread_limit_test";

static bool malloc_and_free_in_a_new_thread() {
    bool ok = false;
    std::thread t([&] {
        void* p = uballoc::malloc(64);
        ok = p != nullptr;
        if (p) uballoc::free(p);
    });
    t.join();
    return ok;
}

int main() {
    cleanup_all_distributed_shms(static_cast<int>(uballoc::MAX_PROCESSES), HEAP_ID);

    char log_path[] = "/tmp/uballoc_test_thread_limit.XXXXXX";
    int log_fd = mkstemp(log_path);
    if (log_fd < 0) {
        std::cerr << "mkstemp failed: " << strerror(errno) << std::endl;
        return 1;
    }

    std::cout << "A process has " << uballoc::MAX_NUM_CORES << " thread slots" << std::endl;
    pid_t pid = fork();
    if (pid == 0) {
        dup2(log_fd, STDOUT_FILENO);
        dup2(log_fd, STDERR_FILENO);
        close(log_fd);
        struct rlimit no_core{0, 0};
        setrlimit(RLIMIT_CORE, &no_core);
        setenv("UBALLOC_HEAP_ID", HEAP_ID, 1);
        setenv("UBALLOC_LOG_LEVEL", "error", 1);
        uballoc::init();
        if (!uballoc::is_initialized()) _exit(3);
        // The main thread takes one slot, new threads take the rest.
        void* p = uballoc::malloc(64);
        if (!p) _exit(4);
        uballoc::free(p);
        for (size_t i = 1; i < uballoc::MAX_NUM_CORES; ++i) {
            if (!malloc_and_free_in_a_new_thread()) _exit(5);
        }
        std::cout << "used " << uballoc::MAX_NUM_CORES << " slots" << std::endl;
        // One thread more than the process has slots: this must not return.
        malloc_and_free_in_a_new_thread();
        _exit(6);
    }
    close(log_fd);

    int status = 0;
    waitpid(pid, &status, 0);
    bool stopped = WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT;

    std::ifstream log(log_path);
    std::stringstream text;
    text << log.rdbuf();
    unlink(log_path);
    const std::string out = text.str();

    const std::string slots = std::to_string(uballoc::MAX_NUM_CORES);
    bool used_every_slot = out.find("used " + slots + " slots") != std::string::npos;
    bool notice = out.find("thread limit exceeded") != std::string::npos &&
                  out.find("thread id " + slots + " ") != std::string::npos;

    for (std::string line; std::getline(text, line);) {
        if (line.find("[E]") != std::string::npos) std::cout << "  " << line << std::endl;
    }

    bool pass = used_every_slot && stopped && notice;
    std::cout << "  used every slot: " << (used_every_slot ? "yes" : "no")
              << ", next thread stopped the process: " << (stopped ? "yes" : "no")
              << ", message names the limit: " << (notice ? "yes" : "no") << std::endl;
    if (!pass) {
        std::cout << "--- child output ---" << std::endl << out << std::endl;
        if (WIFEXITED(status)) std::cout << "child exited with " << WEXITSTATUS(status) << std::endl;
    }

    cleanup_all_distributed_shms(static_cast<int>(uballoc::MAX_PROCESSES), HEAP_ID);
    std::cout << (pass ? "=== thread limit test passed ===" : "=== thread limit test FAILED ===")
              << std::endl;
    return pass ? 0 : 1;
}
