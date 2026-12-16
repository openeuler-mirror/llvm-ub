// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <atomic>
#include <cstdint>

#include "shm_provider.hpp"

namespace uballoc {

// Interleaved allocations: one range of virtual memory in the interleaved
// region whose backing alternates between nodes piece by piece. The start
// of the region holds the table of allocations; the ranges follow it. Every
// process maps the pieces of an allocation at the same addresses.

constexpr size_t INTERLEAVE_TABLE_VA = 16ULL << 20;
constexpr size_t INTERLEAVE_DATA_VA_SIZE = INTERLEAVE_VA_SIZE - INTERLEAVE_TABLE_VA;
constexpr uint32_t INTERLEAVE_MAX_ALLOCS = 1024;
constexpr size_t INTERLEAVE_DEFAULT_PIECE = 4ULL << 20;

enum : uint32_t {
    IV_FREE = 0,       // slot unused
    IV_BUILDING = 1,   // objects are being created
    IV_READY = 2,      // objects exist, pieces can be mapped
    IV_DELETING = 3,   // objects are being deleted
};

struct InterleaveEntry {
    std::atomic<uint32_t> state;
    uint32_t nobjects;      // one object per node
    uint64_t size;          // bytes of the range
    uint32_t piece;         // bytes; the backing node changes at every piece
    uint32_t owner_rank;
    uint64_t offset;        // from the start of the data area
    uint64_t first_object;  // object k of the allocation is named iv<first_object + k>
};

static_assert(sizeof(InterleaveEntry) == 40, "InterleaveEntry must be 40 bytes");

struct InterleaveTable {
    std::atomic<uint64_t> next_offset;      // ranges are handed out from here
    std::atomic<uint64_t> next_object_id;   // object names never repeat
    uint64_t reserved_[6];
    InterleaveEntry entries[INTERLEAVE_MAX_ALLOCS];
};

static_assert(std::atomic<uint64_t>::is_always_lock_free, "InterleaveTable is shared between processes");

inline uint64_t iv_pieces_per_object(const InterleaveEntry& e) {
    return e.size / (static_cast<uint64_t>(e.nobjects) * e.piece);
}

// Piece q of object k of an allocation stands at piece index
// q * nobjects + k of the range, so that every group of nobjects consecutive
// pieces holds one piece of every object.
inline char* iv_piece_address(char* data, const InterleaveEntry& e, uint64_t q, uint32_t k) {
    return data + e.offset + (q * e.nobjects + k) * static_cast<uint64_t>(e.piece);
}

}  // namespace uballoc
