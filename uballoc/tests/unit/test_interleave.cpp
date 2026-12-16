// SPDX-License-Identifier: Apache-2.0

/**
 * @file test_interleave.cpp
 * @brief Interleaved allocations on one node
 *
 * Cases:
 *   IV-1 constants of the interleaved region
 *   IV-2 allocate on the local node, write and read every page, free
 *   IV-3 the range is rounded up to whole pieces
 *   IV-4 invalid arguments are refused
 *   IV-5 two allocations lie apart
 *   IV-6 a second process maps the allocation through its type id
 *   IV-7 two objects on this node back one range piece by piece
 */

#include "uballoc.hpp"
#include "test_helpers.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include <sys/wait.h>
#include <unistd.h>

namespace {

constexpr const char* HEAP_ID = "iv_test";
constexpr uint32_t TID = 777;
constexpr size_t MB = 1ULL << 20;
constexpr size_t PIECE = 4 * MB;

// Number of readable mappings of this process that lie inside [ptr, ptr + size).
// The PROT_NONE reservation around the pieces is not counted.
size_t mapping_count(const void* ptr, size_t size) {
    const uintptr_t lo = reinterpret_cast<uintptr_t>(ptr);
    const uintptr_t hi = lo + size;
    size_t count = 0;
    std::ifstream maps("/proc/self/maps");
    for (std::string line; std::getline(maps, line);) {
        uintptr_t a = 0, b = 0;
        char perms[8] = {0};
        if (std::sscanf(line.c_str(), "%lx-%lx %7s", &a, &b, perms) == 3 && a < hi && b > lo &&
            std::strchr(perms, 'r')) {
            ++count;
        }
    }
    return count;
}

// Every page of a piece starts with the index of the piece.
void write_pattern(void* ptr, size_t size, size_t piece) {
    for (size_t i = 0; i * piece < size; ++i) {
        for (size_t o = 0; o < piece && i * piece + o < size; o += 4096) {
            *reinterpret_cast<uint64_t*>(static_cast<char*>(ptr) + i * piece + o) = i;
        }
    }
}

bool check_pattern(const void* ptr, size_t size, size_t piece) {
    for (size_t i = 0; i * piece < size; ++i) {
        for (size_t o = 0; o < piece && i * piece + o < size; o += 4096) {
            uint64_t v;
            std::memcpy(&v, static_cast<const char*>(ptr) + i * piece + o, sizeof(v));
            if (v != i) {
                std::cout << "  piece " << i << " offset " << o << " holds " << v << std::endl;
                return false;
            }
        }
    }
    return true;
}

void test_constants() {
    std::cout << "[IV-1] constants of the interleaved region..." << std::endl;
    static_assert(sizeof(uballoc::InterleaveTable) <= uballoc::INTERLEAVE_TABLE_VA, "the table fits before the ranges");
    static_assert(uballoc::INTERLEAVE_DATA_VA_SIZE == uballoc::INTERLEAVE_VA_SIZE - uballoc::INTERLEAVE_TABLE_VA, "");
    std::cout << "  region " << (uballoc::INTERLEAVE_VA_SIZE >> 30) << " GB, table "
              << (uballoc::INTERLEAVE_TABLE_VA >> 20) << " MB, " << sizeof(uballoc::InterleaveTable) / 1024
              << " KB of it used: OK" << std::endl;
}

void test_allocate_write_read_free() {
    std::cout << "[IV-2] allocate on the local node, write and read every page..." << std::endl;
    const uint32_t local = uballoc::node_index_local();
    const size_t size = 32 * MB;
    void* p = uballoc::malloc_interleaved(size, 0, &local, 1, PIECE);
    assert(p && "malloc_interleaved");
    std::cout << "  address " << p << ", " << mapping_count(p, size) << " mappings for "
              << size / PIECE << " pieces" << std::endl;
    write_pattern(p, size, PIECE);
    assert(check_pattern(p, size, PIECE));
    assert(uballoc::map_interleaved(p) == p);
    assert(uballoc::free_interleaved(p));
    assert(!uballoc::free_interleaved(p) && "a second free is refused");
    std::cout << "  wrote and read back every page, freed: OK" << std::endl;
}

void test_rounding() {
    std::cout << "[IV-3] the range is rounded up to whole pieces..." << std::endl;
    const uint32_t local = uballoc::node_index_local();
    void* p = uballoc::malloc_interleaved(10 * MB, 0, &local, 1, PIECE);
    assert(p && "malloc_interleaved");
    std::cout << "  " << mapping_count(p, 12 * MB) << " mappings for 10 MB rounded to 12 MB" << std::endl;
    assert(mapping_count(p, 12 * MB) >= 1);
    assert(mapping_count(static_cast<char*>(p) + 12 * MB, 4096) == 0 && "nothing is mapped beyond the range");
    *reinterpret_cast<uint64_t*>(static_cast<char*>(p) + 12 * MB - 4096) = 42;
    assert(*reinterpret_cast<uint64_t*>(static_cast<char*>(p) + 12 * MB - 4096) == 42);
    assert(uballoc::free_interleaved(p));
    std::cout << "  the last page of the rounded range is usable: OK" << std::endl;
}

void test_invalid_arguments() {
    std::cout << "[IV-4] invalid arguments are refused..." << std::endl;
    const uint32_t local = uballoc::node_index_local();
    const uint32_t none = UINT32_MAX - 1;
    assert(uballoc::malloc_interleaved(16 * MB, 0, nullptr, 1, 0) == nullptr);
    assert(uballoc::malloc_interleaved(16 * MB, 0, &local, 0, 0) == nullptr);
    assert(uballoc::malloc_interleaved(0, 0, &local, 1, 0) == nullptr);
    assert(uballoc::malloc_interleaved(16 * MB, 0, &local, 1, 4097) == nullptr);
    assert(uballoc::malloc_interleaved(16 * MB, 0, &none, 1, 0) == nullptr && "no process on that node");
    assert(uballoc::free_interleaved(nullptr) == false);
    std::cout << "  refused: no node list, no nodes, size 0, unaligned piece, unknown node: OK" << std::endl;
}

void test_two_allocations_lie_apart() {
    std::cout << "[IV-5] two allocations lie apart..." << std::endl;
    const uint32_t local = uballoc::node_index_local();
    void* a = uballoc::malloc_interleaved(8 * MB, 0, &local, 1, PIECE);
    void* b = uballoc::malloc_interleaved(8 * MB, 0, &local, 1, PIECE);
    assert(a && b);
    assert(static_cast<char*>(b) - static_cast<char*>(a) >= static_cast<ptrdiff_t>(8 * MB));
    std::memset(a, 0xAA, 8 * MB);
    std::memset(b, 0x55, 8 * MB);
    assert(*static_cast<unsigned char*>(a) == 0xAA && *static_cast<unsigned char*>(b) == 0x55);
    assert(uballoc::free_interleaved(a));
    assert(uballoc::free_interleaved(b));
    std::cout << "  " << static_cast<char*>(b) - static_cast<char*>(a) << " bytes apart: OK" << std::endl;
}

void test_second_process_maps_by_type_id() {
    std::cout << "[IV-6] a second process maps the allocation through its type id..." << std::endl;
    const uint32_t local = uballoc::node_index_local();
    const size_t size = 16 * MB;
    void* p = uballoc::malloc_interleaved(size, TID, &local, 1, PIECE);
    assert(p && "malloc_interleaved");
    write_pattern(p, size, PIECE);

    pid_t pid = fork();
    if (pid == 0) {
        auto& alloc = uballoc::get_global_allocator<uballoc::DistributedShmBackend<>>();
        bool inited = false;
        for (int retry = 0; retry < 10 && !inited; ++retry) {
            alloc.soft_reset();
            alloc.init();
            inited = alloc.is_initialized();
            if (!inited) ::usleep(200000);
        }
        if (!inited) _exit(2);
        bool ok = false;
        for (int i = 0; i < 100 && !ok; ++i) {
            void* q = uballoc::map_interleaved(TID);
            if (q) {
                ok = (q == p) && check_pattern(q, size, PIECE);
                write_pattern(q, size, PIECE);   // the parent reads it back below
            } else {
                ::usleep(100000);
            }
        }
        _exit(ok ? 0 : 1);
    }
    assert(pid > 0);
    int status = 0;
    waitpid(pid, &status, 0);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0 && "the child mapped and verified the range");

    assert(check_pattern(p, size, PIECE));
    assert(uballoc::free_interleaved(p));
    std::cout << "  the child saw the same data at the same address: OK" << std::endl;
}

void test_two_objects_on_this_node() {
    std::cout << "[IV-7] two objects on this node back one range piece by piece..." << std::endl;
    const uint32_t local = uballoc::node_index_local();
    const uint32_t nodes[2] = {local, local};
    const size_t size = 16 * MB;
    void* p = uballoc::malloc_interleaved(size, 0, nodes, 2, PIECE);
    assert(p && "malloc_interleaved");
    const size_t maps = mapping_count(p, size);
    std::cout << "  " << maps << " mappings for " << size / PIECE << " pieces of two objects" << std::endl;
    assert(maps == size / PIECE && "neighbouring pieces belong to different objects, so none merge");
    write_pattern(p, size, PIECE);
    assert(check_pattern(p, size, PIECE));
    assert(uballoc::free_interleaved(p));
    std::cout << "  the whole range is mapped and holds the right data: OK" << std::endl;
}

}  // namespace

int main() {
    setenv("UBALLOC_HEAP_ID", HEAP_ID, 1);
    cleanup_all_distributed_shms(static_cast<int>(uballoc::MAX_PROCESSES), HEAP_ID);
    uballoc::init();
    assert(uballoc::is_initialized());

    test_constants();
    test_allocate_write_read_free();
    test_rounding();
    test_invalid_arguments();
    test_two_allocations_lie_apart();
    test_second_process_maps_by_type_id();
    test_two_objects_on_this_node();

    uballoc::reset();
    cleanup_all_distributed_shms(static_cast<int>(uballoc::MAX_PROCESSES), HEAP_ID);
    std::cout << "\n=== Interleave tests passed ===" << std::endl;
    return 0;
}
