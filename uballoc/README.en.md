# uballoc

**[中文](README.md)** | **English**

C++17 shared memory allocator for multi-process, multi-node deployments on ARMv8.

## Features

- **Three size brackets** (4-per-doubling class granularity):
  - Small: 8 B – 16 KB, 32 KB slabs (37 classes, 4-per-doubling)
  - Large: 16 KB – 2 MB, 4 MB slabs (28 classes, 4-per-doubling)
  - Huge: > 2 MB, 2 MB slots (allocated by slot count)
- **Ladder segment growth**: Small/Large segments grow in 4MB→16MB→64MB→128MB steps; first allocation uses only 4MB (not a full 128MB segment)
- **Distributed shared memory**: fixed-VA mmap, cross-process alloc/free,
  cross-node publish/lookup
- **Multi-process per node**: per-node refcounting, `claim_rank` dead-slot
  detection, `node_index` CAS assignment
- **Freed memory return**: idle segments transition LIVE→DETACHED→RETURNED
  and are returned to the UBSE pool for cross-node reuse
- **Dead-peer heartbeat detection**: an independent background thread periodically increments a heartbeat counter in the process's bootstrap slot; when a peer's counter stops advancing, its borrows are force-released and `wait_for_unreferenced` no longer hangs forever (disable via `UBALLOC_HEARTBEAT_ENABLED=0`)
- **Introspection & defrag**: `return_stats` provides per-slab occupancy, Huge slot stats, empty-segment detection; `defrag_hints` returns live allocations in low-occupancy slabs for app-cooperative defragmentation
- **Lazy attach**: userfaultfd-based on-demand segment attachment for remote
  data
- **CRTP backends**: no virtual calls in the allocation path
- **ARMv8.1 LSE atomics**: compile-time toggleable
- **Crash recovery**: detectable CAS, state logging, cache flush
- **Multi-threaded**: per-thread allocators, cross-thread free
- **Cacheable (CC) cross-node mapping**: on Sharing(CC)+ fabrics (probed from
  `ub_feature`), segments are created cacheable by default; the application
  performs explicit cache maintenance (`uballoc_cache_writeback` /
  `uballoc_cache_invalidate`) for cross-node coherence (AR-24/AR-25). Override
  with `UBALLOC_COHERENCE=cc|nc`.

## Build

### Requirements

- aarch64 (ARMv8.0 minimum; ARMv8.1 LSE optional, on by default)
- GCC 12+ (or Clang 14+)
- CMake 3.16+
- C++17

### Configure

```bash
# POSIX shm (standard Linux /dev/shm, no UBSE dependency)
cmake -B build -DUBALLOC_USE_UBSE=OFF && cmake --build build

# UBSE backend (requires the ubse-client SDK; default)
cmake -B build && cmake --build build
```

### CMake Options

| Option | Default | Description |
|--------|---------|-------------|
| `UBALLOC_USE_UBSE` | ON | Use `UBShmProvider` as default (requires ubse-client) |
| `UBALLOC_LSE` | ON | ARMv8.1 LSE atomic instructions |
| `UBALLOC_LOG` | ON | Distributed path logging |
| `UBALLOC_BUILD_TESTS` | ON | Build tests |
| `UBALLOC_BUILD_EXAMPLES` | ON | Build examples |
| `UBALLOC_RECOVER_CAS` | ON | Detectable CAS for recovery |
| `UBALLOC_RECOVER_LOG` | ON | State logging for recovery |
| `UBALLOC_RECOVER_FLUSH` | OFF | Cache flushing for recovery |

## Quick Start

```bash
# Same UBALLOC_HEAP_ID on every node — picks the bootstrap PID table
export UBALLOC_HEAP_ID=myheap
# CC mode is auto-detected from ub_feature; set UBALLOC_COHERENCE=cc|nc to override
```

```cpp
#include "uballoc.hpp"

// init() reads UBALLOC_HEAP_ID from the environment and discovers
// rank and membership at runtime via the bootstrap PID table.
uballoc::init();

void* p = uballoc::malloc(64);
// ... use p ...
uballoc::free(p);

// finalize() MUST be called before exit (UBSE builds; optional on POSIX).
// Skipping it hangs the process at exit and leaves stale shms that
// block subsequent allocations until the UBSE daemon is restarted.
uballoc::finalize();
```

Run the distributed example on two nodes:

```bash
UBALLOC_HEAP_ID=ubex ./build/ub_example 0 &   # Node 0
UBALLOC_HEAP_ID=ubex ./build/ub_example 1     # Node 1
```

## Cross-Node Publish/Lookup

There are two ways to collaborate across nodes:

**Option 1: Publish/Lookup (`publish` / `lookup_by_type`)** — one side allocates and publishes, the other looks up by `type_id` and reuses the same virtual address:

```cpp
// Node 0: publish a block
void* p = alloc.malloc(64);
alloc.publish(p, 64, /*type_id=*/1);

// Node 1: find and use it
auto info = alloc.lookup_by_type(1);
// info.address is valid on Node 1 too (same fixed VA)
```

**Option 2: Node-targeted allocation (`malloc_on`)** — allocate directly on a specified node, no publish/lookup. The third argument is the target node index; `NodeFallback::Fail` means fail immediately if the target is unreachable (no local fallback):

```cpp
// Allocate 2MB on node 1 (this side is node 0)
void* p = uballoc::malloc_on(2 * 1024 * 1024, /*node_index=*/1,
                             uballoc::NodeFallback::Fail);

// Verify the allocation actually landed on the target node
assert(uballoc::node_index_of(p) == 1);

uballoc::free(p);
```

Use `malloc_on` when the producer already knows which node the data should land on (e.g. placing data on the compute node by NUMA affinity). Use `publish`/`lookup_by_type` when the allocator and consumer are decoupled and the consumer discovers the data on its own.

## Shm Providers

| Provider | Header | Use Case |
|----------|--------|----------|
| `UBShmProvider` | `ubshm_provider.hpp` | Custom machine with ubse (default) |
| `PosixShmProvider` | `shm_provider.hpp` | Standard Linux `/dev/shm` |

## Crash Cleanup

On normal exit you **must call `finalize()` explicitly** — it detaches all shms, waits for them to become unreferenced, and deletes them via `shm_unlink`. **Exiting without calling `finalize()` leaves shms behind**. The cleanup script is for residue from crashed processes (no destructor ran) or cases where `finalize()` was missed:

```bash
# UBShmProvider (ubse) — discovers existing shms and attacher nodes via ubsectl
./scripts/cleanup_shms_ub.sh                            # default UBALLOC_HEAP_ID=heap
UBALLOC_HEAP_ID=myheap ./scripts/cleanup_shms_ub.sh   # custom heap_id

# PosixShmProvider
./scripts/cleanup_shms.sh 2 "" node1
```

## Tests

Unit tests (POSIX or UBSE backend, single node):

```bash
cd build && ctest --output-on-failure
```

Two-node example regression (UBSE backend only): `scripts/run_examples.sh` runs P0 locally and P1 on a remote node via SSH, covering all two-node examples under `example/`, with automatic shm cleanup before/after each example.

```bash
# Basic usage (remote_host is the SSH hostname/IP of the P1 node)
./scripts/run_examples.sh node2
./scripts/run_examples.sh 192.168.x.x
./scripts/run_examples.sh node2 node3           # 3-node multi-proc test
./scripts/run_examples.sh node2 node3 node4     # 4-node multi-proc test

# Print full P0/P1 output (default: only starting/PASS/FAIL)
./scripts/run_examples.sh -v node2

# Specify the remote build dir when the two nodes have different install paths
REMOTE_BUILD_DIR=/home/foo/llvm-ub/uballoc/build ./scripts/run_examples.sh node2
```

Prerequisites: both nodes built with the UBSE backend, passwordless SSH from this node to `remote_host`, and `ubsectl` in PATH on both. `fault_handler_example` requires userfaultfd on both nodes (otherwise it is auto-SKIPped with a reason printed in the summary).

## Documentation

The user manual lives at [`doc/user_manual.en.md`](doc/user_manual.en.md) ([中文版](doc/user_manual.zh.md)).

## Project Layout

```
include/uballoc/    Headers
src/                Source
tests/              Tests
example/            Examples
doc/                User manual
scripts/            Cleanup scripts
```

## License

Apache-2.0. See [`LICENSE`](LICENSE) for the full text.
