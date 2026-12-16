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
    std::cout << "  stride = " << (uballoc::PROCESS_STRIDE_HUGE / TB) << " TB per process: OK" << std::endl;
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

void test_layout_version_bumped() {
    std::cout << "[IL-4] layout version bumped..." << std::endl;
    static_assert(uballoc::SharedLayout::LAYOUT_VERSION >= 14, "stride change moves addresses");
    std::cout << "  LAYOUT_VERSION = " << uballoc::SharedLayout::LAYOUT_VERSION << ": OK" << std::endl;
}

}  // namespace

int main() {
    test_huge_stride_matches_usable_space();
    test_interleave_region_is_shared_and_last();
    test_reservation_shrank();
    test_layout_version_bumped();
    std::cout << "\n=== Interleave layout tests passed ===" << std::endl;
    return 0;
}
