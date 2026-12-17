// SPDX-License-Identifier: Apache-2.0

/**
 * @file interleave_example.cpp
 * @brief Demonstrates an allocation whose backing node changes from piece to piece.
 *
 * One contiguous range of virtual memory is backed alternately by two nodes:
 * every 4 MiB piece belongs to the next node in the list. Every process maps
 * the pieces of the range at the same addresses.
 *
 *   void* p = uballoc::malloc_interleaved(size, type_id, nodes, 2, piece);  // allocate + publish
 *   void* q = uballoc::map_interleaved(type_id);   // the same addresses in another process
 *
 * P1 allocates the range, writes the index of each piece into it and
 * publishes it. P0 maps the range through the type id, checks every piece,
 * writes a mark into every piece and signals P1, which checks the marks and
 * frees the range.
 *
 * P1 allocates and not P0: a node can back a range only while it has a live
 * process, and P0 is already running when P1 starts.
 *
 * Usage (same UBALLOC_HEAP_ID, one process per node):
 *   Node 0:  UBALLOC_HEAP_ID=ivex ./interleave_example 0
 *   Node 1:  UBALLOC_HEAP_ID=ivex ./interleave_example 1
 *
 * The range is used in load/store mode here; cacheable mode is untested.
 * Stale shm cleanup is the runner's responsibility, not the example's.
 */

#include <uballoc.hpp>
#include <iostream>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <unistd.h>

namespace {

constexpr uint32_t TYPE_RANGE = 1200;
constexpr size_t PIECE = 4ULL * 1024 * 1024;    // the backing node changes every 4 MiB
constexpr size_t RANGE = 64ULL * 1024 * 1024;   // 16 pieces
constexpr uint64_t ANSWER_MARK = 0x4153574552ULL;   // "ANSWER"

// State of the exchange, kept in the first word of the range. The range is
// published before P1 has written the pattern, so P0 waits for READY.
constexpr uint32_t STATE_EMPTY = 0;
constexpr uint32_t STATE_READY = 1;
constexpr uint32_t STATE_ANSWERED = 2;

std::atomic<uint32_t>* state_word(void* range) {
    return reinterpret_cast<std::atomic<uint32_t>*>(range);
}

// Piece i (i >= 1) starts with its index; the first word of the range holds
// the state, so piece 0 is left out.
void write_piece_numbers(char* range, size_t size) {
    for (size_t i = 1; i * PIECE < size; ++i) {
        *reinterpret_cast<uint64_t*>(range + i * PIECE) = i;
    }
}

bool check_piece_numbers(const char* range, size_t size) {
    for (size_t i = 1; i * PIECE < size; ++i) {
        uint64_t value;
        std::memcpy(&value, range + i * PIECE, sizeof(value));
        if (value != i) {
            std::cerr << "  piece " << i << " holds " << value << std::endl;
            return false;
        }
    }
    return true;
}

// P0's answer: the last word of every piece.
void write_answer(char* range, size_t size) {
    for (size_t i = 0; i * PIECE < size; ++i) {
        *reinterpret_cast<uint64_t*>(range + (i + 1) * PIECE - sizeof(uint64_t)) = ANSWER_MARK;
    }
}

bool check_answer(const char* range, size_t size) {
    for (size_t i = 0; i * PIECE < size; ++i) {
        uint64_t value;
        std::memcpy(&value, range + (i + 1) * PIECE - sizeof(uint64_t), sizeof(value));
        if (value != ANSWER_MARK) {
            std::cerr << "  piece " << i << " carries no answer (it holds " << value << ")" << std::endl;
            return false;
        }
    }
    return true;
}

bool wait_for_state(std::atomic<uint32_t>* state, uint32_t expected, int timeout_s) {
    for (int i = 0; i < timeout_s * 10; ++i) {
        if (state->load(std::memory_order_acquire) == expected) return true;
        usleep(100000);
    }
    return false;
}

int run_first_process() {
    std::cout << "  P0: waiting for the range published as type " << TYPE_RANGE << " (up to 60 s)..."
              << std::endl;
    auto info = uballoc::lookup_by_type_blocking(TYPE_RANGE, 60000);
    if (info.owner_process < 0) {
        std::cerr << "FAIL: nothing was published as type " << TYPE_RANGE << std::endl;
        return 1;
    }
    std::cout << "  P0: found the range: owner=P" << info.owner_process << " address=" << info.address
              << " size=" << info.size << " bytes" << std::endl;

    void* q = uballoc::map_interleaved(TYPE_RANGE);
    if (!q) {
        std::cerr << "FAIL: map_interleaved returned null" << std::endl;
        return 1;
    }
    std::cout << "  P0: mapped it at " << q << " (the same address as in P1: "
              << (q == info.address ? "yes" : "no") << ")" << std::endl;

    std::atomic<uint32_t>* state = state_word(q);
    if (!wait_for_state(state, STATE_READY, 30)) {
        std::cerr << "FAIL: P1 did not finish writing the range" << std::endl;
        return 1;
    }
    if (!check_piece_numbers(static_cast<const char*>(q), info.size)) {
        std::cerr << "FAIL: the piece numbers are wrong" << std::endl;
        return 1;
    }
    std::cout << "  P0: every piece carries its number: "
              << (info.size / PIECE - 1) << " pieces read through the interleaved range" << std::endl;

    write_answer(static_cast<char*>(q), info.size);
    state->store(STATE_ANSWERED, std::memory_order_release);
    std::cout << "  P0: wrote a mark into every piece and signalled P1" << std::endl;
    std::cout << "  P0: done" << std::endl;
    return 0;
}

int run_second_process() {
    // With one process on each of two nodes the node indices are 0 and 1.
    const uint32_t me = uballoc::node_index_local();
    const uint32_t nodes[2] = {me, 1u - me};

    std::cout << "  P1: allocating " << (RANGE >> 20) << " MB interleaved over nodes " << nodes[0]
              << " and " << nodes[1] << ", " << (PIECE >> 20) << " MB per piece..." << std::endl;
    void* p = uballoc::malloc_interleaved(RANGE, TYPE_RANGE, nodes, 2, PIECE);
    if (!p) {
        std::cerr << "FAIL: malloc_interleaved returned null. Is P0 running on the other node?"
                  << std::endl;
        return 1;
    }
    std::cout << "  P1: range at " << p << ", " << (RANGE / PIECE) << " pieces; piece i is backed by node "
              << "nodes[i % 2]" << std::endl;

    char* range = static_cast<char*>(p);
    write_piece_numbers(range, RANGE);
    state_word(p)->store(STATE_READY, std::memory_order_release);
    std::cout << "  P1: wrote the number of every piece into the range" << std::endl;

    if (!wait_for_state(state_word(p), STATE_ANSWERED, 60)) {
        std::cerr << "FAIL: P0 did not answer within 60 s" << std::endl;
        uballoc::free_interleaved(p);
        return 1;
    }
    if (!check_answer(range, RANGE)) {
        std::cerr << "FAIL: the marks of P0 are missing" << std::endl;
        uballoc::free_interleaved(p);
        return 1;
    }
    std::cout << "  P1: the mark of P0 is in all " << (RANGE / PIECE) << " pieces" << std::endl;

    if (!uballoc::free_interleaved(p)) {
        std::cerr << "FAIL: free_interleaved did not recognise the range" << std::endl;
        return 1;
    }
    std::cout << "  P1: freed the range" << std::endl;
    std::cout << "  P1: done" << std::endl;
    return 0;
}

}  // namespace

int main(int argc, char* argv[]) {
    if (argc != 2 || (std::atoi(argv[1]) != 0 && std::atoi(argv[1]) != 1)) {
        std::cerr << "Usage: " << argv[0] << " <app_pid>\n"
                  << "  app_pid: 0 on the first node (reads the range), 1 on the second (allocates it)\n"
                  << "  Node 0:  UBALLOC_HEAP_ID=ivex " << argv[0] << " 0\n"
                  << "  Node 1:  UBALLOC_HEAP_ID=ivex " << argv[0] << " 1\n";
        return 1;
    }
    const int app_pid = std::atoi(argv[1]);

    const char* heap_id = std::getenv("UBALLOC_HEAP_ID");
    if (!heap_id || !*heap_id) {
        std::cerr << "Error: UBALLOC_HEAP_ID not set.\n"
                  << "  export UBALLOC_HEAP_ID=ivex" << std::endl;
        return 1;
    }

    std::cout << "=== Interleaved Allocation Example ===" << std::endl;
    std::cout << "  UBALLOC_HEAP_ID=" << heap_id << ", app_pid=" << app_pid << std::endl;

    uballoc::init();
    if (!uballoc::is_initialized()) {
        std::cerr << "Error: allocator initialization failed." << std::endl;
        return 1;
    }
    std::cout << "  rank=" << uballoc::rank() << ", node=" << uballoc::node_index_local() << std::endl;

    const int rc = (app_pid == 0) ? run_first_process() : run_second_process();
    std::cout << (rc == 0 ? "\n=== interleave_example complete (P" : "\n=== interleave_example FAILED (P")
              << app_pid << ") ===" << std::endl;

    uballoc::finalize();
    return rc;
}
