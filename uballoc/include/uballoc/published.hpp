// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <cstddef>
#include <atomic>

#include "thread.hpp"  // MAX_PROCESSES (for owner-field width static_assert)

namespace uballoc {

// ---------------------------------------------------------------------------
// Million-type-id published registry (see million_type_id_registry.md).
//
// A single shared direct-indexed array: entries[type_id]. Each entry is
// 16 bytes (two uint64_t atomics). The registry lives in a dedicated shm
// mapped at a fixed VA offset after the Huge data area. P0 creates it;
// all processes discover it via the BootstrapBlock.
// ---------------------------------------------------------------------------

// One published entry — 16 bytes, naturally aligned.
//
// meta word bit layout:
//   [63]    active (1 = published, 0 = free or mid-publish)
//   [62:60] owner rank (0-7)
//   [59:0]  address offset from va_base (45 bits needed, 60 available)
//
// meta == 0  →  inactive (slot free)
//
// The address is stored as an offset from va_base (not a full pointer)
// so that offset 0 is never a valid data address — it falls in the
// metadata area, making meta == 0 an unambiguous "free" sentinel.
struct PublishedEntryV2 {
    std::atomic<uint64_t> meta;
    std::atomic<uint64_t> size;
};

static_assert(sizeof(PublishedEntryV2) == 16, "PublishedEntryV2 must be 16 bytes");
static_assert(alignof(PublishedEntryV2) == 8, "PublishedEntryV2 must be 8-byte aligned");

// Meta word field extraction/packing.
constexpr uint64_t PUBLISHED_ACTIVE_BIT  = 1ULL << 63;
constexpr int      PUBLISHED_OWNER_SHIFT = 60;
constexpr uint64_t PUBLISHED_OWNER_MASK  = 0x7ULL << 60;
constexpr uint64_t PUBLISHED_ADDR_MASK   = (1ULL << 60) - 1;

// The owner field is 3 bits (0x7 << 60), so it can only hold rank 0..7.
// MAX_PROCESSES must therefore be <= 8, or a rank >= 8 would alias into the
// address/active bits (silent publication corruption). Fail at compile time
// rather than silently truncating at publish time.
static_assert(MAX_PROCESSES <= 8,
              "PUBLISHED_OWNER_MASK is 3 bits (0x7); MAX_PROCESSES must be <= 8 "
              "or owner rank >= 8 would corrupt the meta word's address/active bits");
static_assert((PUBLISHED_OWNER_MASK >> PUBLISHED_OWNER_SHIFT) >= (MAX_PROCESSES - 1),
              "owner field width must cover the highest valid rank (MAX_PROCESSES-1)");

// Default registry capacity (entries). Override via UBALLOC_MAX_TYPE_ID.
constexpr uint32_t DEFAULT_MAX_TYPE_ID = 1'000'000;

// VA space reserved for the registry (must cover the largest capacity
// the user might configure). 4 GB accommodates 256M entries.
constexpr size_t REGISTRY_VA_SIZE = 4ULL << 30;  // 4 GB

// Per-chunk shm cap. The UBSE daemon rejects shm creates above ~160 MB
// with UBS_ENGINE_ERR_OUT_OF_RANGE (measured on UBEngine 1.1.10.0.b152:
// 152 MiB accepted, 160,000,000 rejected), so large registries are split
// into chunks of at most 128 MiB, mapped contiguously inside the reserved
// registry VA. The direct-index arithmetic is unaffected: chunk c covers
// ids [c*REGISTRY_CHUNK_ENTRIES, (c+1)*REGISTRY_CHUNK_ENTRIES) and sits
// at REGISTRY_OFFSET + c*REGISTRY_CHUNK_BYTES.
constexpr size_t REGISTRY_CHUNK_BYTES = 128ULL << 20;             // 128 MiB
constexpr size_t REGISTRY_CHUNK_ENTRIES =
    REGISTRY_CHUNK_BYTES / sizeof(PublishedEntryV2);              // 8M ids
constexpr uint32_t REGISTRY_MAX_CHUNKS =
    static_cast<uint32_t>(REGISTRY_VA_SIZE / REGISTRY_CHUNK_BYTES);  // 32

// Return type of lookup_by_type / lookup_by_address (unchanged from V1).
struct PublishedInfo {
    void* address = nullptr;
    size_t size = 0;
    uint32_t type_id = 0;
    int owner_process = -1;
};

} // namespace uballoc
