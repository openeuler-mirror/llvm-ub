// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <iostream>
#include <cassert>
#include <unistd.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <cstring>
#include <fstream>

#include "uballoc.hpp"

//  Named ArBackend (not Backend) so it can never shadow/conflict
//  with the local aliases used by the pre-existing unit tests.
using ArBackend = uballoc::DistributedShmBackend<>;

// Uses the backend's ShmProvider for proper naming conventions.
// On UBSE, shm names use "ub-" prefix; on POSIX, they use "/" prefix.
// This function handles both transparently.
//
// Enumerates the heap's actual live shms via a prefix listing and unlinks
// exactly those. The previous blind grid (max_procs x 4 classes x 8 slabs)
// issued hundreds of daemon RPCs per heap for names that never existed —
// thousands per suite run — could not reach slabs beyond s7, and missed
// heap-level shms (bootstrap, registry). max_procs is kept for signature
// compatibility only. The prefix listing is bare strncmp, so a heap whose id
// is a strict prefix of another (e.g. "foo" vs "foo-bar") would have its
// shms joined by the other heap's shms in the listing.
// heap_shm_is_valid_name() filters those out by the full
// shm_name()/bootstrap_shm_name() grammar before unlink. An empty heap_id
// is rejected (empty prefix would match every shm — destructive).
static void cleanup_all_distributed_shms(int max_procs, const std::string& heap_id = "heap") {
    using ShmProvider = uballoc::DistributedShmBackend<>::ShmProvider;
    (void)max_procs;
    if (heap_id.empty()) {
        std::cerr << "cleanup_all_distributed_shms: empty heap_id — skipping "
                     "(empty prefix would match every shm)" << std::endl;
        return;
    }
    // Register no-op log callback before any UBSE calls to silence
    // verbose UBSE runtime logs during cleanup.
    ShmProvider::provider_init();
    // Retry the entire cleanup loop a few times. On UBSE, the daemon
    // processes detach asynchronously — the first pass detaches, and a
    // subsequent pass (after the daemon processes the detach) can delete.
    for (int pass = 0; pass < 3; ++pass) {
        ShmProvider::shm_unlink(ShmProvider::bootstrap_shm_name(heap_id));
        ShmProvider::shm_unlink(ShmProvider::shm_registry_name(heap_id));
        const auto names =
            ShmProvider::shm_list_with_prefix(ShmProvider::heap_shm_prefix(heap_id));
        bool any = false;
        for (const auto& n : names) {
            if (!ShmProvider::heap_shm_is_valid_name(heap_id, n)) {
                continue;
            }
            ShmProvider::shm_unlink(n);
            any = true;
        }
        if (!any) break;  // all cleaned
        ::usleep(200000);  // 200ms between passes to let daemon process detaches
    }
}

static inline void check_child(int status) {
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        std::cerr << "  CHILD FAILED: ";
        if (WIFSIGNALED(status)) std::cerr << "signal " << WTERMSIG(status);
        else std::cerr << "exit " << WEXITSTATUS(status);
        std::cerr << std::endl;
        assert(0);
    }
}

// ---------------------------------------------------------------------------
// AR heap-id management
// ---------------------------------------------------------------------------

// Per-binary heap id; AR_HEAP_ID overrides the default for parallel runs.
inline std::string ar_heap_id(const char* default_id) {
    const char* env = ::getenv("AR_HEAP_ID");
    return (env && *env) ? std::string(env) : std::string(default_id);
}

inline void ar_set_heap_id(const std::string& id) {
    ::setenv("UBALLOC_HEAP_ID", id.c_str(), 1);
}

inline void ar_unset_heap_id() {
    ::unsetenv("UBALLOC_HEAP_ID");
}

inline uballoc::GlobalAllocator<ArBackend>& ar_alloc() {
    return uballoc::get_global_allocator<ArBackend>();
}

inline void ar_pre_case_cleanup(const std::string& heap_id) {
    cleanup_all_distributed_shms(static_cast<int>(uballoc::MAX_PROCESSES), heap_id);
}

// Parent-side (P0) init: env must already be set.
// NOTE: no init_thread(0) here — thread ids are GLOBAL per-rank blocks
// ([rank*num_cores, (rank+1)*num_cores)); pinning id 0 is only valid for
// rank 0. On a rank>0 process it underflows focus()'s local_idx and
// corrupts/asserts. Auto-registration (ensure_thread_init) hands out the
// correct global id for every rank, and for rank 0 it is 0 — identical to
// the old explicit call.
inline void ar_parent_init() {
    auto& alloc = ar_alloc();
    bool inited = false;
    for (int retry = 0; retry < 5 && !inited; ++retry) {
        alloc.soft_reset();
        alloc.init();
        inited = alloc.is_initialized();
        if (!inited) ::usleep(500000);
    }
    assert(inited && "ar_parent_init: init failed after 5 retries");
}

// Child-side init after fork. soft_reset() clears inherited fork state.
// Thread init is handled inside init() (all paths call ensure_thread_init
// within the library).
// NOTE: The old warning about ensure_thread_init() causing SIGSEGV via
// the TLS init wrapper (_ZTH) is no longer relevant — per-test targets
// now define UBALLOC_NO_EXTERN_TEMPLATE (CMakeLists.txt), so the test
// binary instantiates its own templates and the TLS init wrapper is
// available locally.
inline void ar_child_init() {
    auto& alloc = ar_alloc(); 
    alloc.soft_reset();
    alloc.init();
    assert(alloc.is_initialized());
}

// ---------------------------------------------------------------------------
// AR /proc/self/maps parsing
// ---------------------------------------------------------------------------

struct ArMapRegion {
    uintptr_t start = 0;
    uintptr_t end = 0;
    char perms[5] = "----";
};

inline std::vector<ArMapRegion> ar_parse_maps() {
    std::vector<ArMapRegion> out;
    std::ifstream f("/proc/self/maps");
    std::string line;
    while (std::getline(f, line)) {
        // format: start-end perms offset dev inode [path]
        uintptr_t start = 0, end = 0;
        char perms[5] = "----";
        if (std::sscanf(line.c_str(), "%lx-%lx %4s", &start, &end, perms) == 3) {
            ArMapRegion r;
            r.start = start;
            r.end = end;
            std::memcpy(r.perms, perms, sizeof(r.perms));
            out.push_back(r);
        }
    }
    // /proc/self/maps is sorted by start; keep the invariant for callers.
    std::sort(out.begin(), out.end(),
              [](const ArMapRegion& a, const ArMapRegion& b) { return a.start < b.start; });
    return out;
}

// True if any mapping contains the byte at addr.
inline bool ar_maps_contains(const std::vector<ArMapRegion>& regions, uintptr_t addr) {
    for (const auto& r : regions) {
        if (addr >= r.start && addr < r.end) return true;
    }
    return false;
}

// Bytes of [lo, hi) covered by the union of mappings. /proc/self/maps
// regions are non-overlapping and sorted, so a sequential scan detects holes.
inline uint64_t ar_maps_covered_bytes(const std::vector<ArMapRegion>& regions,
                                      uintptr_t lo, uintptr_t hi) {
    uint64_t covered = 0;
    uintptr_t cursor = lo;
    for (const auto& r : regions) {
        if (r.end <= cursor) continue;
        if (r.start > cursor) break;  // hole before this region
        uintptr_t e = (r.end < hi) ? r.end : hi;
        if (e > cursor) {
            covered += e - cursor;
            cursor = e;
        }
        if (cursor >= hi) break;
    }
    return covered;
}

// Find the start of the first contiguous covered span of at least min_size
// bytes. 
inline uintptr_t ar_find_large_span_start(const std::vector<ArMapRegion>& regions,
                                          uint64_t min_size) {
    for (size_t i = 0; i < regions.size(); ++i) {
        uintptr_t start = regions[i].start;
        uintptr_t cursor = regions[i].end;
        for (size_t j = i + 1; j < regions.size(); ++j) {
            if (regions[j].start > cursor) break;  // hole
            if (regions[j].end > cursor) cursor = regions[j].end;
        }
        if (cursor - start >= min_size) return start;
    }
    return 0;
}

// Same as ar_find_large_span_start but also returns the span's end. Used by
// cases that verify an address falls within the shm VA reservation
// [start, end).
struct ArLargeSpan { uintptr_t start = 0; uintptr_t end = 0; };
inline ArLargeSpan ar_find_large_span(const std::vector<ArMapRegion>& regions,
                                      uint64_t min_size) {
    for (size_t i = 0; i < regions.size(); ++i) {
        uintptr_t start = regions[i].start;
        uintptr_t cursor = regions[i].end;
        for (size_t j = i + 1; j < regions.size(); ++j) {
            if (regions[j].start > cursor) break;  // hole
            if (regions[j].end > cursor) cursor = regions[j].end;
        }
        if (cursor - start >= min_size) return {start, cursor};
    }
    return {0, 0};
}

// ---------------------------------------------------------------------------
// AR /proc/self/status fields (kB)
// ---------------------------------------------------------------------------

inline long ar_status_kB(const char* key) {
    std::ifstream f("/proc/self/status");
    std::string line;
    while (std::getline(f, line)) {
        if (line.rfind(key, 0) == 0) {
            long kb = -1;
            std::sscanf(line.c_str(), "%*s %ld", &kb);
            return kb;
        }
    }
    return -1;
}

// ---------------------------------------------------------------------------
// AR pipe helpers (fork synchronization)
// ---------------------------------------------------------------------------

inline void ar_write_fd(int fd, const void* buf, size_t n) {
    const char* p = static_cast<const char*>(buf);
    size_t off = 0;
    while (off < n) {
        ssize_t w = ::write(fd, p + off, n - off);
        assert(w > 0);
        off += static_cast<size_t>(w);
    }
}

inline void ar_read_fd(int fd, void* buf, size_t n) {
    char* p = static_cast<char*>(buf);
    size_t off = 0;
    while (off < n) {
        ssize_t r = ::read(fd, p + off, n - off);
        assert(r > 0);
        off += static_cast<size_t>(r);
    }
}

inline void ar_write_byte(int fd, char c) { ar_write_fd(fd, &c, 1); }

inline char ar_read_byte(int fd) {
    char c = 0;
    ar_read_fd(fd, &c, 1);
    return c;
}