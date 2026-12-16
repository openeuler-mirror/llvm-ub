// SPDX-License-Identifier: Apache-2.0

#include "uballoc.hpp"
#include "uballoc.h"
#include <cstring>

extern "C" {

void uballoc_init(void) {
    uballoc::get_global_allocator().init();
}

void uballoc_init_thread(uint16_t thread_id) {
    uballoc::get_global_allocator().init_thread(thread_id);
}

void *uballoc_malloc(size_t size) {
    return uballoc::get_global_allocator().malloc(size);
}

void *uballoc_malloc_on(size_t size, uint32_t node_index,
                        uballoc_node_fallback_t fallback) {
    return uballoc::get_global_allocator().malloc_on(
        size, node_index, static_cast<uballoc::NodeFallback>(fallback));
}

uint32_t uballoc_node_index_local(void) {
    return uballoc::get_global_allocator().node_index_local();
}

uint32_t uballoc_node_index_of(const void *pointer) {
    return uballoc::get_global_allocator().node_index_of(pointer);
}

void *uballoc_malloc_interleaved(size_t size, uint32_t type_id,
                                 const uint32_t *nodes, size_t node_count,
                                 size_t piece_size) {
    return uballoc::get_global_allocator().malloc_interleaved(
        size, type_id, nodes, node_count, piece_size);
}

void *uballoc_map_interleaved(uint32_t type_id) {
    return uballoc::get_global_allocator().map_interleaved(type_id);
}

bool uballoc_free_interleaved(void *pointer) {
    return uballoc::get_global_allocator().free_interleaved(pointer);
}

bool uballoc_cache_writeback(void *pointer, size_t len) {
    return uballoc::get_global_allocator().cache_writeback(pointer, len);
}

bool uballoc_cache_invalidate(void *pointer, size_t len) {
    return uballoc::get_global_allocator().cache_invalidate(pointer, len);
}

void uballoc_free(void *pointer) {
    uballoc::get_global_allocator().free(pointer);
}

bool uballoc_unpublish_by_type(uint32_t type_id) {
    return uballoc::get_global_allocator().unpublish_by_type(type_id);
}

void *uballoc_realloc(void *pointer, size_t size) {
    return uballoc::get_global_allocator().realloc(pointer, size);
}

size_t uballoc_usable_size(void *pointer) {
    return uballoc::get_global_allocator().usable_size(pointer);
}

void *uballoc_memalign(size_t size, size_t alignment) {
    return uballoc::get_global_allocator().memalign(size, alignment);
}

void *uballoc_malloc_published(size_t size, uint32_t type_id) {
    return uballoc::get_global_allocator().malloc(size, type_id);
}

int uballoc_lookup_by_type(uint32_t type_id, uballoc_published_info_t *out) {
    if (!out) return -1;
    uballoc::PublishedInfo info =
        uballoc::get_global_allocator().lookup_by_type(type_id);
    out->address = info.address;
    out->size = info.size;
    out->type_id = info.type_id;
    out->owner_process = info.owner_process;
    return (info.owner_process >= 0) ? 0 : 1;
}

int uballoc_lookup_by_type_blocking(uint32_t type_id, int timeout_ms,
                                    uballoc_published_info_t *out) {
    if (!out) return -1;
    uballoc::PublishedInfo info =
        uballoc::get_global_allocator().lookup_by_type_blocking(type_id, timeout_ms);
    out->address = info.address;
    out->size = info.size;
    out->type_id = info.type_id;
    out->owner_process = info.owner_process;
    return (info.owner_process >= 0) ? 0 : 1;
}

bool uballoc_enable_fault_handler(void) {
    return uballoc::get_global_allocator().enable_fault_handler();
}

void uballoc_disable_fault_handler(void) {
    uballoc::get_global_allocator().disable_fault_handler();
}

bool uballoc_enable_userfaultfd(void) {
    return uballoc::get_global_allocator().enable_userfaultfd();
}

void uballoc_disable_userfaultfd(void) {
    uballoc::get_global_allocator().disable_userfaultfd();
}

void uballoc_reset(void) {
    uballoc::get_global_allocator().reset();
}

void uballoc_finalize(void) {
    uballoc::get_global_allocator().finalize();
}

void uballoc_soft_reset(void) {
    uballoc::get_global_allocator().soft_reset();
}

bool uballoc_is_initialized(void) {
    return uballoc::get_global_allocator().is_initialized();
}

void uballoc_purge(void) {
    uballoc::get_global_allocator().purge();
}

void uballoc_return_stats(uballoc_return_stats_t *out) {
    if (!out) return;
    uballoc::get_global_allocator().init();
    uballoc::ReturnStats s = uballoc::return_stats();
    out->segments_live         = s.segments_live;
    out->segments_detached     = s.segments_detached;
    out->segments_returned     = s.segments_returned;
    out->total_detached_count  = s.total_detached_count;
    out->total_returned_count  = s.total_returned_count;
    out->requested_from_os_bytes = s.requested_from_os_bytes;
    out->returned_to_os_bytes    = s.returned_to_os_bytes;
    out->allocated_to_app_bytes  = s.allocated_to_app_bytes;
    out->freed_from_app_bytes    = s.freed_from_app_bytes;
    out->fragmentation_ratio    = s.fragmentation_ratio;
}

size_t uballoc_defrag_hints(double threshold,
                            uballoc_defrag_hint_t *out,
                            size_t max_hints) {
    if (!out || max_hints == 0) return 0;
    uballoc::get_global_allocator().init();
    auto hints = uballoc::get_global_allocator().defrag_hints(threshold, max_hints);
    size_t n = std::min(hints.size(), max_hints);
    for (size_t i = 0; i < n; i++) {
        out[i].ptr = hints[i].ptr;
        out[i].size = hints[i].size;
        out[i].occupancy = hints[i].occupancy;
    }
    return n;
}

}
