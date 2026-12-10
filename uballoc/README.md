# uballoc

**中文** | **[English](README.en.md)**

面向 ARMv8 多进程、多节点部署的 C++17 共享内存分配器。

## 特性

- **三档大小分类**（每倍增 4 类的粒度）：
  - Small：8 B – 16 KB，32 KB slab（37 类，4-per-doubling）
  - Large：16 KB – 2 MB，4 MB slab（28 类，4-per-doubling）
  - Huge：> 2 MB，2 MB 槽位（按 slot 数量分配）
- **段递进式分配**：Small/Large 段按 4MB→16MB→64MB→128MB 阶梯增长，首次分配仅占 4MB（非满段 128MB）
- **分布式共享内存**：固定虚址 mmap，跨进程分配/释放，跨节点发布/查找
- **节点内多进程**：按节点引用计数，`claim_rank` 死槽位检测，`node_index` CAS 分配
- **空闲内存回收**：空闲段经历 LIVE→DETACHED→RETURNED 状态流转，归还至 UBSE 池供跨节点复用
- **死节点心跳检测**：独立后台线程周期递增心跳计数器至 bootstrap 槽位；peer 计数器停止推进时自动强制释放其借用段，`wait_for_unreferenced` 不再永久挂起（可通过 `UBALLOC_HEARTBEAT_ENABLED=0` 关闭）
- **内省与碎片整理**：`return_stats` 提供 per-slab 占用率、Huge slot 统计、空段检测；`defrag_hints` 返回低占用 slab 中的活跃分配列表，供应用协作式碎片整理
- **延迟挂接**：基于 userfaultfd 的远端数据按需挂接
- **CRTP 后端**：分配路径中无虚函数调用
- **ARMv8.1 LSE 原子指令**：编译期开关
- **崩溃恢复**：可检测 CAS、状态日志、缓存刷新
- **多线程**：每线程分配器，跨线程释放
- **可缓存（CC）跨节点映射**：在 Sharing(CC)+ fabric 上（由 `ub_feature` 探测），
  默认创建可缓存段；应用通过显式 cache 维护（`uballoc_cache_writeback` /
  `uballoc_cache_invalidate`）保证跨节点一致性（AR-24/AR-25）。可通过
  `UBALLOC_COHERENCE=cc|nc` 覆盖。

## 构建

### 环境要求

- aarch64（最低 ARMv8.0；ARMv8.1 LSE 可选，默认开启）
- GCC 12+（或 Clang 14+）
- CMake 3.16+
- C++17

### 配置

```bash
# POSIX 共享内存（标准 Linux /dev/shm，无 UBSE 依赖）
cmake -B build -DUBALLOC_USE_UBSE=OFF && cmake --build build

# UBSE 后端（需要 ubse-client SDK；默认）
cmake -B build && cmake --build build
```

### CMake 选项

| 选项 | 默认值 | 说明 |
|------|--------|------|
| `UBALLOC_USE_UBSE` | ON | 使用 `UBShmProvider` 作为默认后端（需要 ubse-client） |
| `UBALLOC_LSE` | ON | ARMv8.1 LSE 原子指令 |
| `UBALLOC_LOG` | ON | 分布式路径日志 |
| `UBALLOC_BUILD_TESTS` | ON | 构建测试 |
| `UBALLOC_BUILD_EXAMPLES` | ON | 构建示例 |
| `UBALLOC_RECOVER_CAS` | ON | 可检测 CAS（用于恢复） |
| `UBALLOC_RECOVER_LOG` | ON | 状态日志（用于恢复） |
| `UBALLOC_RECOVER_FLUSH` | OFF | 缓存刷新（用于恢复） |

## 快速上手

```bash
# 每个节点上设置相同的 UBALLOC_HEAP_ID —— 用于选取引导 PID 表
export UBALLOC_HEAP_ID=myheap
# CC 模式由 ub_feature 自动探测；设 UBALLOC_COHERENCE=cc|nc 可覆盖
```

```cpp
#include "uballoc.hpp"

// init() 从环境变量读取 UBALLOC_HEAP_ID，运行时通过引导 PID 表
// 发现自身 rank 与集群成员关系。
uballoc::init();

void* p = uballoc::malloc(64);
// ... 使用 p ...
uballoc::free(p);

// 退出前必须调用 finalize()（UBSE 构建必选；POSIX 后端可选）
// 不调用会在进程退出时挂起或残留 shm，阻塞后续分配直到 UBSE 守护进程重启。
uballoc::finalize();
```

在两个节点上运行分布式示例：

```bash
UBALLOC_HEAP_ID=ubex ./build/ub_example 0 &   # 节点 0
UBALLOC_HEAP_ID=ubex ./build/ub_example 1     # 节点 1
```

## 跨节点发布/查找

跨节点协作有两种方式：

**方式一：发布/查找（publish / lookup_by_type）** —— 一端分配后发布，另一端按 type_id 查找复用同一虚址：

```cpp
// 节点 0：发布一个块
void* p = alloc.malloc(64);
alloc.publish(p, 64, /*type_id=*/1);

// 节点 1：查找并使用
auto info = alloc.lookup_by_type(1);
// info.address 在节点 1 上同样有效（相同固定虚址）
```

**方式二：节点定向分配（malloc_on）** —— 直接在指定节点上分配，无需发布-查找。第三个参数指定目标节点索引，`NodeFallback::Fail` 表示目标不可达时直接失败（不回退到本地）：

```cpp
// 在节点 1 上分配 2MB（本端为节点 0）
void* p = uballoc::malloc_on(2 * 1024 * 1024, /*node_index=*/1,
                             uballoc::NodeFallback::Fail);

// 验证分配确实落在目标节点
assert(uballoc::node_index_of(p) == 1);

uballoc::free(p);
```

`malloc_on` 适用于生产者预先知道数据该落在哪个节点的场景（如按 NUMA 亲和性把数据放到计算节点）。`publish`/`lookup_by_type` 适用于分配方与使用方解耦、由消费方主动发现数据的场景。

## 共享内存后端

| 后端 | 头文件 | 适用场景 |
|------|--------|----------|
| `UBShmProvider` | `ubshm_provider.hpp` | 配备 ubse 的定制机型（默认） |
| `PosixShmProvider` | `shm_provider.hpp` | 标准 Linux `/dev/shm` |

## 崩溃清理

正常退出时**必须显式调用 `finalize()`** —— 它会 detach 所有 shm、等待无人引用后通过 `shm_unlink` 删除。**未调 `finalize()` 直接退出会残留 shm**。清理脚本用于崩溃进程（未执行析构）或遗漏 `finalize()` 的残留资源：

```bash
# UBShmProvider（ubse）—— 通过 ubsectl 发现已有 shm 及挂接节点
./scripts/cleanup_shms_ub.sh                            # 默认 UBALLOC_HEAP_ID=heap
UBALLOC_HEAP_ID=myheap ./scripts/cleanup_shms_ub.sh   # 自定义 heap_id

# PosixShmProvider
./scripts/cleanup_shms.sh 2 "" node1
```

## 测试

单元测试（POSIX 或 UBSE 后端，单机）：

```bash
cd build && ctest --output-on-failure
```

双节点 example 回归（仅 UBSE 后端）：`scripts/run_examples.sh` 在本地跑 P0、经 SSH 在远端跑 P1，覆盖 `example/` 下全部双节点示例，每个示例前后自动做 shm 清理。

```bash
# 基本用法（remote_host 为 P1 所在节点的 SSH 主机名/IP）
./scripts/run_examples.sh node2
./scripts/run_examples.sh 192.168.x.x
./scripts/run_examples.sh node2 node3           # 三节点多进程测试
./scripts/run_examples.sh node2 node3 node4     # 四节点多进程测试

# 打印 P0/P1 的完整输出（默认只显示 starting/PASS/FAIL）
./scripts/run_examples.sh -v node2

# 两节点构建路径不同时指定远端构建目录
REMOTE_BUILD_DIR=/home/foo/llvm-ub/uballoc/build ./scripts/run_examples.sh node2
```

前提：两端均为 UBSE 后端构建、本端到 `remote_host` 免密 SSH、两端 `ubsectl` 在 PATH。`fault_handler_example` 需两端 userfaultfd 可用（否则自动 SKIP 并在汇总打印原因）。

## 文档

用户手册位于 [`doc/user_manual.zh.md`](doc/user_manual.zh.md)（[`英文版`](doc/user_manual.en.md)）。

## 目录结构

```
include/uballoc/    头文件
src/                源文件
tests/              测试
example/            示例
doc/                用户手册
scripts/            清理脚本
```

## 许可证

Apache-2.0。完整文本见 [`LICENSE`](LICENSE)。
