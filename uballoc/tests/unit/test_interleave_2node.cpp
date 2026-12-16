// SPDX-License-Identifier: Apache-2.0

/**
 * @file test_interleave_2node.cpp
 * @brief Interleaved allocation over two nodes
 *
 * Built but not registered with ctest; scripts/run_examples.sh runs it:
 *   test_interleave_2node peer      on the second node, started first
 *   test_interleave_2node creator   on the first node
 *
 * The creator allocates a range whose backing alternates between the two
 * nodes every 4 MB, writes the index of each piece into every page and
 * publishes the range. The peer maps it through the type id, checks every
 * page, writes a second pattern and reports the result through a published
 * block. The creator checks the second pattern and frees the range.
 */

#include "uballoc.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <unistd.h>

namespace {

constexpr uint32_t TID_RANGE = 9101;
constexpr uint32_t TID_ACK = 9102;
constexpr uint64_t ACK_OK = 0x49564F4BULL;      // "IVOK"
constexpr uint64_t ACK_BAD = 0x49564241ULL;      // "IVBA"
constexpr size_t MB = 1ULL << 20;
constexpr size_t PIECE = 4 * MB;
constexpr size_t SIZE = 16 * MB;

size_t readable_mappings(const void* ptr, size_t size) {
    const uintptr_t lo = reinterpret_cast<uintptr_t>(ptr);
    const uintptr_t hi = lo + size;
    size_t count = 0;
    FILE* f = std::fopen("/proc/self/maps", "r");
    if (!f) return 0;
    char line[512];
    while (std::fgets(line, sizeof line, f)) {
        unsigned long a = 0, b = 0;
        char perms[8] = {0};
        if (std::sscanf(line, "%lx-%lx %7s", &a, &b, perms) == 3 && a < hi && b > lo &&
            std::strchr(perms, 'r')) {
            ++count;
        }
    }
    std::fclose(f);
    return count;
}

// Prints the mappings that lie inside [ptr, ptr + size).
void dump_mappings(const void* ptr, size_t size) {
    const uintptr_t lo = reinterpret_cast<uintptr_t>(ptr);
    const uintptr_t hi = lo + size;
    FILE* f = std::fopen("/proc/self/maps", "r");
    if (!f) return;
    char line[512];
    while (std::fgets(line, sizeof line, f)) {
        unsigned long a = 0, b = 0;
        if (std::sscanf(line, "%lx-%lx", &a, &b) == 2 && a < hi && b > lo) {
            line[std::strcspn(line, "\n")] = 0;
            std::cout << "    " << line << std::endl;
        }
    }
    std::fclose(f);
}

// Every page of piece i starts with base + i.
void write_pattern(void* ptr, size_t size, uint64_t base) {
    for (size_t i = 0; i * PIECE < size; ++i) {
        for (size_t o = 0; o < PIECE; o += 4096) {
            std::memcpy(static_cast<char*>(ptr) + i * PIECE + o, &base, sizeof(base));
            *reinterpret_cast<uint64_t*>(static_cast<char*>(ptr) + i * PIECE + o) += i;
        }
    }
}

bool check_pattern(const void* ptr, size_t size, uint64_t base) {
    for (size_t i = 0; i * PIECE < size; ++i) {
        for (size_t o = 0; o < PIECE; o += 4096) {
            uint64_t v;
            std::memcpy(&v, static_cast<const char*>(ptr) + i * PIECE + o, sizeof(v));
            if (v != base + i) {
                std::cout << "  piece " << i << " holds " << v << ", expected " << base + i << std::endl;
                return false;
            }
        }
    }
    return true;
}

int run_peer() {
    uballoc::init();
    if (!uballoc::is_initialized()) {
        std::cerr << "peer: init failed" << std::endl;
        return 2;
    }
    std::cout << "peer: joined as rank " << uballoc::rank() << ", node " << uballoc::node_index_local()
              << std::endl;
    auto info = uballoc::lookup_by_type_blocking(TID_RANGE, 120000);
    if (info.owner_process < 0) {
        std::cout << "peer: the range was not published" << std::endl;
        return 1;
    }
    void* q = uballoc::map_interleaved(TID_RANGE);
    if (!q) {
        std::cout << "peer: mapping the range failed" << std::endl;
        return 1;
    }
    const size_t maps = readable_mappings(q, info.size);
    bool ok = check_pattern(q, info.size, 0);
    std::cout << "peer: range at " << q << ", " << info.size / MB << " MB, " << maps << " mappings for "
              << info.size / PIECE << " pieces, data from the creator "
              << (ok ? "correct" : "WRONG") << std::endl;
    write_pattern(q, info.size, 1000000);
    void* ack = uballoc::malloc(64, TID_ACK);
    if (!ack) {
        std::cout << "peer: cannot publish the result" << std::endl;
        return 1;
    }
    *reinterpret_cast<uint64_t*>(ack) = ok ? ACK_OK : ACK_BAD;

    for (int i = 0; i < 600; ++i) {
        if (uballoc::lookup_by_type(TID_RANGE).owner_process < 0) break;
        ::usleep(100000);
    }
    std::cout << "peer: done" << std::endl;
    return ok ? 0 : 1;
}

int run_creator() {
    uballoc::init();
    if (!uballoc::is_initialized()) {
        std::cerr << "creator: init failed" << std::endl;
        return 2;
    }
    const uint32_t me = uballoc::node_index_local();
    std::cout << "creator: rank " << uballoc::rank() << ", node " << me << std::endl;

    // The other node must have a live process; wait for it to join.
    void* p = nullptr;
    uint32_t nodes[2] = {me, me};
    for (int attempt = 0; attempt < 150 && !p; ++attempt) {
        for (uint32_t other = 0; other < 4 && !p; ++other) {
            if (other == me) continue;
            nodes[0] = other;
            nodes[1] = me;
            p = uballoc::malloc_interleaved(SIZE, 0, nodes, 2, PIECE);
        }
        if (!p) ::usleep(200000);
    }
    if (!p) {
        std::cout << "creator: no second node with a live process" << std::endl;
        return 1;
    }
    std::cout << "creator: " << readable_mappings(p, SIZE) << " readable mappings for " << SIZE / PIECE
              << " pieces before the first write" << std::endl;
    dump_mappings(p, SIZE);
    write_pattern(p, SIZE, 0);
    if (uballoc::get_global_allocator().publish(p, SIZE, TID_RANGE) < 0) {
        std::cout << "creator: publishing the range failed" << std::endl;
        return 1;
    }
    std::cout << "creator: range at " << p << " backed by nodes " << nodes[0] << " and " << nodes[1]
              << ", " << readable_mappings(p, SIZE) << " mappings for " << SIZE / PIECE << " pieces"
              << std::endl;

    auto ack = uballoc::lookup_by_type_blocking(TID_ACK, 60000);
    bool peer_ok = false;
    if (ack.owner_process >= 0 && ack.address) {
        peer_ok = std::memcmp(ack.address, &ACK_OK, sizeof(ACK_OK)) == 0;
    }
    bool mine_ok = check_pattern(p, SIZE, 1000000);
    const bool freed = uballoc::free_interleaved(p);
    const size_t left = readable_mappings(p, SIZE);
    std::cout << "creator: the peer found the data " << (peer_ok ? "correct" : "WRONG")
              << "; the second pattern from the peer is " << (mine_ok ? "correct" : "WRONG") << "; freed "
              << (freed ? "yes" : "no") << ", " << left << " mappings left" << std::endl;
    const bool pass = peer_ok && mine_ok && freed && left == 0;
    std::cout << "RESULT: " << (pass ? "PASS" : "FAIL") << std::endl;
    return pass ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    const std::string role = argc > 1 ? argv[1] : "";
    int rc = 2;
    if (role == "peer") rc = run_peer();
    else if (role == "creator") rc = run_creator();
    else std::cerr << "usage: test_interleave_2node peer|creator" << std::endl;
    std::cout.flush();
    // Leave without the allocator's teardown: while the other node still
    // holds the heap it waits for objects that only go away when this
    // process has exited.
    std::_Exit(rc);
}
