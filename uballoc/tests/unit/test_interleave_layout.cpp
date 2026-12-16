// SPDX-License-Identifier: Apache-2.0

// Layout changes made on the feat-interleave branch before the interleaving
// feature itself:
//   1. The Huge bracket's per-process VA stride is no larger than the space a
//      process can actually fill (MAX_SEGMENTS x SEGMENT_VA_SIZE).
//   2. One interleaved region, shared by all processes, is part of the VA
//      reservation and lies after the registry.

#include <uballoc.hpp>
#include <iostream>
#include <uballoc/shm_provider.hpp>
#include <uballoc/shared_layout.hpp>

namespace {

constexpr size_t TB = 1ULL << 40;
constexpr size_t GB = 1ULL << 30;

void test_huge_stride_matches_usable_space() {
    std::cout << "[IL-1] Huge bracket stride equals the usable space..." << std::endl;
    static_assert(uballoc::PROCESS_STRIDE_HUGE == uballoc::MAX_SEGMENTS * uballoc::SEGMENT_VA_SIZE,
                  "a larger stride only reserves address space that can never hold a segment");
    static_assert(uballoc::PROCESS_STRIDE_HUGE == uballoc::PROCESS_STRIDE_SMALL, "");
    std::cout << "  stride = " << (uballoc::PROCESS_STRIDE_HUGE / GB) << " GB per process: OK" << std::endl;
}

void test_interleave_region_is_shared_and_last() {
    std::cout << "[IL-2] interleaved region: one shared region after the registry..." << std::endl;
    static_assert(uballoc::INTERLEAVE_VA_SIZE == 256 * GB, "shared 256 GB region");
    static_assert(uballoc::INTERLEAVE_OFFSET == uballoc::REGISTRY_OFFSET + uballoc::REGISTRY_VA_SIZE,
                  "the region starts right after the registry");
    static_assert(uballoc::VA_RESERVATION_SIZE == uballoc::INTERLEAVE_OFFSET + uballoc::INTERLEAVE_VA_SIZE,
                  "the reservation covers the interleaved region and nothing beyond it");
    std::cout << "  offset = " << (uballoc::INTERLEAVE_OFFSET / TB) << " TB, size = "
              << (uballoc::INTERLEAVE_VA_SIZE / GB) << " GB: OK" << std::endl;
}

void test_reservation_shrank() {
    std::cout << "[IL-3] total reservation..." << std::endl;
    constexpr size_t old_small_large = 64 * TB;
    constexpr size_t old_huge = 48 * TB;
    constexpr size_t new_huge = uballoc::DATA_HUGE_STRIDE;
    static_assert(old_huge - new_huge == 16 * TB, "16 TB of unusable reservation removed");
    static_assert(uballoc::VA_RESERVATION_SIZE < old_small_large + old_huge, "smaller than before, even with the new region");
    std::cout << "  " << (uballoc::VA_RESERVATION_SIZE / TB) << " TB + "
              << ((uballoc::VA_RESERVATION_SIZE % TB) / GB) << " GB (was 112 TB + 36 GB): OK" << std::endl;
}

void test_process_limit_and_thread_ids() {
    std::cout << "[IL-5] 256 processes; thread ids and owner field still fit..." << std::endl;
    static_assert(uballoc::MAX_PROCESSES == 256, "process limit raised to 256");
    static_assert(uballoc::MAX_NUM_CORES == 255, "255 threads per process keep thread ids 16-bit");
    static_assert(uballoc::COUNT_THREAD == uballoc::MAX_NUM_CORES * uballoc::MAX_PROCESSES, "");
    static_assert(uballoc::COUNT_THREAD <= 65535, "thread ids are 16-bit");
    static_assert(uballoc::MAX_SEGMENTS * uballoc::SEGMENT_VA_SIZE <= uballoc::PROCESS_STRIDE_SMALL, "");
    static_assert(uballoc::MAX_HUGE_SLOTS * uballoc::HugeSize::SLAB_SIZE <= uballoc::PROCESS_STRIDE_HUGE, "huge slots fit in their stride");
    static_assert((uballoc::PUBLISHED_OWNER_MASK >> uballoc::PUBLISHED_OWNER_SHIFT) == (uballoc::MAX_PROCESSES - 1), "owner field covers every rank");
    static_assert((uballoc::PUBLISHED_ADDR_MASK & uballoc::PUBLISHED_OWNER_MASK) == 0, "owner field must not overlap the address");
    std::cout << "  " << uballoc::MAX_PROCESSES << " processes, " << uballoc::MAX_NUM_CORES
              << " threads per process, " << uballoc::COUNT_THREAD << " thread ids, "
              << uballoc::MAX_SEGMENTS << " segments per bracket per process: OK" << std::endl;
}

void test_per_process_sizes_fit_their_space() {
    std::cout << "[IL-6] metadata and bootstrap block sizes..." << std::endl;
    auto layout = uballoc::compute_distributed_shared_region_layout<
        uballoc::DistributedShmBackend<>::AllocatorShared>(0, uballoc::MAX_PROCESSES, 0, 0, 0);
    assert(layout.total_size <= uballoc::PROCESS_STRIDE_META);
    assert(sizeof(uballoc::BootstrapBlock) <= 32ULL * 1024 * 1024);
    std::cout << "  metadata " << (layout.total_size / (1ULL << 20)) << " MB per process (space "
              << (uballoc::PROCESS_STRIDE_META / (1ULL << 20)) << " MB), bootstrap "
              << (sizeof(uballoc::BootstrapBlock) / (1ULL << 20)) << " MB: OK" << std::endl;
}

void test_layout_version_bumped() {
    std::cout << "[IL-4] layout version bumped..." << std::endl;
    static_assert(uballoc::SharedLayout::LAYOUT_VERSION >= 16, "stride and process-limit changes move addresses");
    std::cout << "  LAYOUT_VERSION = " << uballoc::SharedLayout::LAYOUT_VERSION << ": OK" << std::endl;
}

}  // namespace

int main() {
    test_huge_stride_matches_usable_space();
    test_interleave_region_is_shared_and_last();
    test_process_limit_and_thread_ids();
    test_per_process_sizes_fit_their_space();
    test_reservation_shrank();
    test_layout_version_bumped();
    std::cout << "\n=== Interleave layout tests passed ===" << std::endl;
    return 0;
}
