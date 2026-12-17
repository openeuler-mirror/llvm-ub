// SPDX-License-Identifier: Apache-2.0

#ifndef UBALLOC_H
#define UBALLOC_H

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Initialize the allocator for this process.
 *
 * Reads `UBALLOC_HEAP_ID` from the environment and discovers the process rank
 * and total membership at runtime via a bootstrap shared-memory PID table.
 * No need to know process_id or total_processes in advance — every process
 * just sets `UBALLOC_HEAP_ID` to the same string and calls `uballoc_init()`.
 *
 * Usage:
 *   export UBALLOC_HEAP_ID=myheap
 *   ./worker & ./worker & ./worker   # any number, any order
 *
 * CONTRACT: applications MUST call `uballoc_init()` before any direct access
 * to remote shared memory (i.e., before dereferencing pointers obtained from
 * `uballoc_lookup_by_type*` or any out-of-band VA coordination). The
 * `uballoc_malloc`/`uballoc_free`/`uballoc_lookup_by_type*` family auto-calls
 * `uballoc_init()` on first use as a safety net, but explicit init() is the
 * recommended pattern for code that touches remote shms before any allocator
 * call.
 *
 * Calling this explicitly is optional when only using uballoc_malloc/free —
 * those functions auto-init on first use if `UBALLOC_HEAP_ID` is set.
 *
 * Idempotent: calling it again after initialization is a no-op.
 *
 * If `UBALLOC_HEAP_ID` is not set, this function aborts with an error.
 */
void uballoc_init(void);

/**
 * Initialize the allocator for this thread.
 *
 * `thread_id` must be (1) unique for each thread and (2) less than `thread_count`.
 */
void uballoc_init_thread(uint16_t thread_id);

void *uballoc_malloc(size_t size);

void uballoc_free(void *pointer);

/**
 * Unpublish a previously published region by its type_id (O(1)).
 * Only the publishing process can unpublish. Returns true on success.
 */
bool uballoc_unpublish_by_type(uint32_t type_id);

/**
 * Node-targeted allocation: allocate memory whose physical backing is
 * `node_index` (a logical node id; see uballoc_node_index_local()). When
 * this process already owns free capacity on that node it is reused;
 * otherwise a new segment is provisioned on the node (UBSE provider).
 *
 * `fallback` selects the behavior when the node cannot serve the request
 * (invalid node, no live rank on the node, growth failure, or the
 * single-node POSIX provider with node != 0):
 *   UBALLOC_NODE_FALLBACK_FAIL  - return NULL
 *   UBALLOC_NODE_FALLBACK_LOCAL - fall back to plain (local-first) malloc
 *   UBALLOC_NODE_FALLBACK_ANY   - fall back to plain malloc
 *
 * The returned pointer is freed with uballoc_free() like any other
 * allocation. Huge-class sizes have no node targeting and apply the
 * fallback directly.
 */
typedef enum uballoc_node_fallback {
    UBALLOC_NODE_FALLBACK_FAIL = 0,
    UBALLOC_NODE_FALLBACK_LOCAL = 1,
    UBALLOC_NODE_FALLBACK_ANY = 2,
} uballoc_node_fallback_t;

void *uballoc_malloc_on(size_t size, uint32_t node_index,
                        uballoc_node_fallback_t fallback);

/** The caller's own (logical) node index. */
uint32_t uballoc_node_index_local(void);

/**
 * The logical backing node of an allocation. Returns (uint32_t)-1 when
 * unknown: not a uballoc pointer, a Huge-class allocation, or a segment
 * whose owning rank's metadata is not mapped locally.
 */
uint32_t uballoc_node_index_of(const void *pointer);

/**
 * Interleaved allocation: one range of virtual memory whose backing node
 * changes every `piece_size` bytes, cycling through `nodes` (an array of
 * `node_count` logical node indices as for uballoc_malloc_on; the value
 * (uint32_t)-1 means this process's node). Every process maps the pieces of
 * an allocation at the same addresses.
 *
 * The range is a multiple of node_count x piece_size and at least `size`
 * bytes. `piece_size` 0 selects 4 MiB; any other value must divide 128 MiB,
 * that is a power of two from one page to 128 MiB. Every process that uses
 * the range needs one mapping per piece: 80 GB with 2 MiB pieces are 40,960
 * mappings, with 1 MiB pieces 81,920, more than the default limit of a
 * process. Each node provides range_size / node_count bytes of memory.
 *
 * When `type_id` is not 0, the range is published under it; other processes
 * obtain it with uballoc_map_interleaved(). The pointer is published before
 * the caller can initialize the memory; see uballoc_malloc_published().
 *
 * Returns the address of the range, or NULL when a node has no live
 * process, cannot provide the memory, or the interleaved region is full.
 */
void *uballoc_malloc_interleaved(size_t size, uint32_t type_id,
                                 const uint32_t *nodes, size_t node_count,
                                 size_t piece_size);

/**
 * Map in this process the interleaved allocation published under `type_id`
 * by another process. Returns its address, or NULL when nothing is
 * published under `type_id` or the pieces cannot be mapped.
 */
void *uballoc_map_interleaved(uint32_t type_id);

/**
 * Delete an interleaved allocation: unpublish it, remove its pieces from
 * this process and delete the memory objects. Every other process must
 * have stopped using the range first. Returns true on success.
 */
bool uballoc_free_interleaved(void *pointer);

/**
 * Application-managed cache maintenance — writer side.
 *
 * Cleans cache lines covering [pointer, pointer+len) to the Point of
 * Coherency (ARMv8: dc cvac + dsb sy) so a peer reader, after calling
 * uballoc_cache_invalidate on its side, observes the fresh data. Used to
 * publish writes on CC (cacheable) cross-node segments per the protocol:
 *   writer: write data -> (release publish: store flag) -> uballoc_cache_writeback
 *   reader: (acquire) -> uballoc_cache_invalidate -> read
 * The writeback MUST come AFTER the release store (not before), so the
 * freshly-stored flag is flushed to the Point of Coherency along with the
 * payload. The library's internal code (claim_rank, set_slot_ready,
 * registry publish) follows this order; examples and applications must too.
 *
 * SAFETY GATE: the segment backing `pointer` MUST be CC. Calling this on
 * an NC segment is rejected (returns false) — NC segments are strongly
 * consistent and explicit cache maintenance is both unnecessary and
 * unsafe (the node-killer lesson). The explicit API is the only sanctioned
 * path; the recovery path's implicit flush() remains gated by
 * UBALLOC_RECOVER_FLUSH (separate concern).
 *
 * `len` is rounded up to SIZE_CACHE_LINE (64B) internally. Callers should
 * align to 64B to avoid false sharing with adjacent writer's cache lines.
 *
 * Returns true on success, false if rejected (NC segment, foreign pointer,
 * or uninitialized).
 */
bool uballoc_cache_writeback(void *pointer, size_t len);

/**
 * Application-managed cache maintenance — reader side.
 *
 * Clean+invalidate cache lines covering [pointer, pointer+len) (ARMv8:
 * dc civac + dsb sy) so the next read fetches fresh data from the Point
 * of Coherency. Pairs with uballoc_cache_writeback on the writer side.
 *
 * NOTE: ARMv8 dc civac first cleans dirty lines to the Point of Coherency,
 * then invalidates. The caller MUST NOT have written to any byte in
 * [pointer, pointer+len) (or any byte sharing a 64B cache line with that
 * range) since the last cache_writeback — otherwise the clean step writes
 * the caller's stale dirty copy back to PoC, clobbering the peer writer's
 * just-published data ("lost update"). Split fields a peer mutates (e.g.
 * a spinlock) from read-only payload fields into separate 64B cache lines.
 *
 * SAFETY GATE: same as uballoc_cache_writeback — CC segments only, NC
 * segments rejected. Returns true on success, false if rejected.
 */
bool uballoc_cache_invalidate(void *pointer, size_t len);

void *uballoc_realloc(void *pointer, size_t size);

/**
 * Returns the usable size of the allocation at `pointer`.
 *
 * This is the size-class (slab/slot) size, which may be larger than the
 * originally requested size due to internal fragmentation. Applications
 * can use this to right-size allocations and avoid unnecessary reallocs
 * (e.g., if `uballoc_usable_size(ptr) >= new_size`, no realloc needed).
 *
 * Returns 0 for NULL or unrecognized pointers.
 */
size_t uballoc_usable_size(void *pointer);

void *uballoc_memalign(size_t size, size_t alignment);

/**
 * Information about a published allocation, returned by lookup functions.
 * `owner_process` is -1 when the lookup found nothing.
 */
typedef struct {
    void   *address;        /* pointer to the published memory region      */
    size_t  size;           /* size in bytes of the published allocation   */
    uint32_t type_id;       /* application-defined type id                 */
    int     owner_process;  /* process id of the owner, or -1 if not found */
} uballoc_published_info_t;

/**
 * Allocate `size` bytes and publish the pointer under `type_id` in one call.
 *
 * On publish failure, the allocation is freed and NULL is returned.
 *
 * Race-condition note: the pointer is published before the caller can
 * initialize the memory. Callers needing data-readiness sync should store an
 * atomic ready flag inside the published region and set it after this call
 * returns; lookers should spin on that flag.
 *
 * Returns the allocated pointer on success, NULL on failure.
 */
void *uballoc_malloc_published(size_t size, uint32_t type_id);

/**
 * Non-blocking lookup: find the most recent allocation published under
 * `type_id` by any process. Writes the result into `out`. If nothing is
 * found, `out->owner_process` is set to -1.
 *
 * Returns 0 on success (found), non-zero if not found.
 */
int uballoc_lookup_by_type(uint32_t type_id, uballoc_published_info_t *out);

/**
 * Blocking lookup: polls every 100ms until `type_id` is found or the
 * timeout expires. A negative `timeout_ms` waits forever. Writes the
 * result into `out`.
 *
 * Returns 0 on success (found), non-zero on timeout.
 */
int uballoc_lookup_by_type_blocking(uint32_t type_id, int timeout_ms,
                                    uballoc_published_info_t *out);

/* -------------------------------------------------------------------------
 * Fault handler: SIGSEGV-handler-based lazy-attach for remote segments.
 *
 * After enabling, if a thread accesses a remote segment's VA before
 * check_remote_segments() has attached it, the handler mmaps the segment
 * using a pre-registered device fd. The faulting instruction re-executes
 * and succeeds. This is a safety net for the eager-attach race window;
 * the primary attach mechanism is still check_remote_segments().
 *
 * Must be called AFTER uballoc_init().
 * Opt-in — the handler is NOT installed by default. Applications with
 * their own SIGSEGV handler can install uballoc's first; non-uballoc
 * faults chain to the previous handler.
 *
 * Returns true on success, false on failure (e.g., sigaltstack alloc failed).
 * ------------------------------------------------------------------------- */
bool uballoc_enable_fault_handler(void);

/* Disable the fault handler. Restores the previous SIGSEGV handler and
 * clears the segment registry. Called automatically on reset()/soft_reset().
 * Safe to call even if the handler was never enabled. */
void uballoc_disable_fault_handler(void);

/* -------------------------------------------------------------------------
 * userfaultfd handler: primary lazy-attach when uffd is available.
 *
 * Tries userfaultfd first; falls back to the SIGSEGV handler if uffd
 * is unavailable (ENOSYS or EPERM). The uffd handler runs in a separate
 * thread in normal thread context, so it can discover + attach segments
 * on demand (calling ubs_mem_shm_attach, which uses sockets/malloc).
 *
 * Must be called AFTER uballoc_init().
 * Opt-in — the handler is NOT installed by default.
 *
 * Returns true on success, false on failure.
 * ------------------------------------------------------------------------- */
bool uballoc_enable_userfaultfd(void);

/* Disable the uffd handler. Stops the handler thread, closes the uffd fd,
 * and mprotect the reservation back to PROT_NONE. Called automatically on
 * reset()/soft_reset(). Safe to call even if the handler was never enabled. */
void uballoc_disable_userfaultfd(void);

/* -------------------------------------------------------------------------
 * Reset / finalize functions.
 *
 * uballoc_reset(): full teardown — detaches/deletes shms (UBSE) or
 * unlinks them (POSIX), then clears all state. Call this when a process
 * is done with the allocator and wants to re-init with a different
 * heap_id.
 *
 * uballoc_finalize(): same as uballoc_reset() but intended for exit-time
 * cleanup. On UBSE builds this MUST be called on every exit path before
 * `main()` returns — omitting it can hang the process at exit and leave
 * stale shms that block subsequent allocations until the UBSE daemon is
 * restarted (the ~GlobalAllocator destructor races with the UBSE SDK's
 * __cxa_atexit teardown). On POSIX the destructor path is reliable, so
 * finalize() is optional (recommended for portability).
 *
 * uballoc_soft_reset(): clears in-memory state WITHOUT touching shms.
 * Used by fork children that inherited the parent's state.
 * ------------------------------------------------------------------------- */
void uballoc_reset(void);
void uballoc_finalize(void);
void uballoc_soft_reset(void);

/* Returns true if the allocator has been initialized. */
bool uballoc_is_initialized(void);

/* -------------------------------------------------------------------------
 * Memory reclaim API.
 *
 * uballoc_purge(): Immediately return all idle segments to the OS,
 *                  skipping decay timers. For LIVE segments with
 *                  live_slab_count==0, performs detach+delete in one
 *                  step; for DETACHED segments, performs delete.
 *
 * uballoc_return_stats(): Query memory reclaim statistics. Fills the
 *                         output struct with segment state counts,
 *                         cumulative transition counts, and byte-level
 *                         memory flow statistics.
 * ------------------------------------------------------------------------- */
void uballoc_purge(void);

typedef struct {
    /* Segment snapshot (current state counts) */
    size_t segments_live;
    size_t segments_detached;
    size_t segments_returned;

    /* Cumulative transitions */
    size_t total_detached_count;
    size_t total_returned_count;

    /* Byte-level cumulative statistics */
    uint64_t requested_from_os_bytes;
    uint64_t returned_to_os_bytes;
    uint64_t allocated_to_app_bytes;
    uint64_t freed_from_app_bytes;
    double   fragmentation_ratio;
} uballoc_return_stats_t;

void uballoc_return_stats(uballoc_return_stats_t *out);

/* -------------------------------------------------------------------------
 * Defragmentation hints.
 *
 * Returns a list of live allocations in slabs whose occupancy is below
 * `threshold`. The application should relocate these allocations:
 *
 *     for each hint:
 *         new = uballoc_malloc(hint.size)
 *         memcpy(new, hint.ptr, hint.size)
 *         fix_references(hint.ptr, new)   // application-specific
 *         uballoc_free(hint.ptr)
 *
 * This is the Redis activedefrag pattern: the allocator provides
 * visibility (which slabs are sparse), the application provides
 * pointer-fixing. The allocator cannot move objects because it does
 * not know reference relationships.
 *
 * threshold: 0.0~1.0. Slabs with occupancy < threshold are included.
 *            e.g., 0.5 = slabs less than 50% full.
 * out:       output array of hints.
 * max_hints: capacity of the output array.
 *
 * Returns: number of hints written to `out` (may be less than the total
 *          available if `max_hints` is too small).
 * ------------------------------------------------------------------------- */
typedef struct {
    void*  ptr;             /* pointer to the live allocation             */
    size_t size;            /* usable size of the allocation               */
    double occupancy;        /* memory region occupancy (0.0~1.0)         */
} uballoc_defrag_hint_t;

size_t uballoc_defrag_hints(double threshold,
                            uballoc_defrag_hint_t *out,
                            size_t max_hints);

/* -------------------------------------------------------------------------
 * Macro overload: uballoc_malloc(...) dispatches to uballoc_malloc_published
 * when called with 2 arguments (size, type_id), or to uballoc_malloc when
 * called with 1 argument (size). This provides a uniform call site:
 *
 *     void* a = uballoc_malloc(64);              // plain malloc
 *     void* b = uballoc_malloc(64, TYPE_BUFFER); // malloc + publish
 *
 * C++ callers should prefer the overloaded GlobalAllocator::malloc methods
 * directly. This macro is primarily for C callers who want the convenience
 * of a single entry point.
 *
 * To bypass the macro (e.g., taking a function pointer), use the explicit
 * function name: uballoc_malloc_published or uballoc_malloc.
 * ------------------------------------------------------------------------- */
#ifdef __cplusplus
/* In C++ the compiler resolves the overload directly; no macro needed.  The
 * macro is undefined so the function name refers to the plain C function. */
#else
#define UBALLOC_GET_MACRO(_1, _2, NAME, ...) NAME
#define uballoc_malloc(...) UBALLOC_GET_MACRO(__VA_ARGS__, uballoc_malloc_published, uballoc_malloc)(__VA_ARGS__)
#endif

#ifdef __cplusplus
}
#endif

#endif /* UBALLOC_H */
