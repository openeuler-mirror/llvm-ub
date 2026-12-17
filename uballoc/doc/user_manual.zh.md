# uballoc用户手册

**中文** | **[English](user_manual.en.md)**

本手册帮助用户全面了解uballoc分布式共享内存分配器的项目背景、安装部署、快速入门及API使用方法。

---

# 项目介绍

## 项目简介

uballoc是专为aarch64架构、Linux操作系统下多进程多节点分布式部署场景设计的C++17共享内存分配器。uballoc使用固定虚拟地址（VA）映射、透明大页、userfaultfd（uffd）与SIGSEGV fault handler等技术，实现了跨进程共享内存的统一分配/释放、基于type_id的发布与发现、动态成员发现、崩溃恢复等能力，可最大限度地降低多节点间数据搬运开销，提升分布式应用性能与可扩展性。

适用场景：分布式共享内存的申请、释放、发布、发现、跨节点访问等。

## 特性介绍

**表1** uballoc特性介绍

| 特性名称 | 特性介绍 |
|---------|---------|
| 三档位尺寸分级堆 | 将对象按大小划分为Small（8B–16KB，37类，4-per-doubling间距，32KB slab）、Large（16KB–2MB，28类，4-per-doubling间距，4MB slab）、Huge（≥2MB，2MB slot）三档位，每次分配匹配最接近的档位，降低内部碎片（≤25%）。 |
| 段递进式分配 | Small/Large段按4MB→16MB→64MB→128MB阶梯增长，首次分配仅占4MB而非满段128MB，降低首次分配的内存占用（三档首次分配总计12MB vs 384MB）。Huge段保持128MB不变。 |
| 固定VA跨进程共享 | 预留约96TB虚拟地址空间，所有节点采用相同VA基址（`DEFAULT_VA_BASE=0x200000000000`），使同一指针在所有进程语义等价，无需地址翻译。 |
| 基于type_id的发布/发现 | 调用`malloc(size, type_id)`一次完成分配与发布；任一进程可通过`lookup_by_type(type_id)`阻塞或非阻塞地发现其他进程发布的区域，`owner_process`通过CAS原子登记，保证一种type_id只有一个所有者。 |
| 动态成员发现 | 设置环境变量`UBALLOC_HEAP_ID`后，进程通过自举（bootstrap）共享内存块自动发现rank与总成员数，无需提前知晓`rank`或`total_processes`。 |
| uffd默认开启 | 构造器优先级102自动装配uffd handler线程，按需加载远端数据段；当uffd不可用时，回退至SIGSEGV fault handler。`init()`末尾亦会调用`try_enable_uffd_locked()`。 |
| 异步内存归还 | 支持SYNC/ASYNC两种模式将空闲段（Small/Large）归还给操作系统。ASYNC模式（默认）由后台线程定时扫描归还，malloc/free热路径零开销；SYNC模式在malloc/free内联触发。通过`decay1`/`decay2`定时器控制LIVE→DETACHED→RETURNED状态机转换，`purge()`可跳过定时器立即归还。 |
| 内存统计与内省 | 通过`return_stats()`查询内存流转统计：从OS申请字节数、归还OS字节数、分配给应用字节数、应用释放字节数，以及碎片率`fragmentation_ratio`。ASYNC模式下后台线程每30轮扫描自动输出`[RECLAIM-STATS]`日志。 |
| 碎片整理 | `uballoc::usable_size(ptr)`返回分配的可用大小（可用于right-sizing避免不必要realloc）；`uballoc::defrag_hints(threshold)`返回低占用率内存区域中的活跃分配列表，应用执行malloc+memcpy+fixrefs+free完成协作式碎片整理。 |
| 节点定向分配 | `uballoc::malloc_on(size, node_index, fallback)`分配物理上位于指定节点的内存——优先复用本进程在该节点的空闲容量，否则通过UBSE provider API在该节点上新供段。`uballoc::node_index_local()`/`uballoc::node_index_of(ptr)`提供节点身份查询。详见[节点定向分配](#节点定向分配)。 |
| 交错分配 | `uballoc::malloc_interleaved(size, type_id, nodes, node_count, piece_size)`分配一段连续区间，其背书节点每 `piece_size` 字节在`nodes`中轮换一次；其他进程用`map_interleaved(type_id)`映射。 |
| CRTP零开销后端 | 后端通过CRTP静态分派，分配热路径无虚函数调用；可选ARMv8.1 LSE原子指令，编译期开关。 |
| 崩溃恢复 | 可检测CAS、状态日志、缓存刷写三档可选机制，支持崩溃后扫描重建分配器状态。 |
| 死节点心跳检测 | 每进程由独立后台线程周期递增心跳计数器至 bootstrap 槽位（默认间隔 5s）。peer 的计数器停止推进超过 `UBALLOC_DEAD_PEER_TIMEOUT_MS`（默认 30s）时，判定为死亡：自动强制释放其借用段，`wait_for_unreferenced` 不再永久挂起。可通过 `UBALLOC_HEARTBEAT_ENABLED=0` 关闭。详见[死节点心跳检测](#死节点心跳检测)。 |

## 安装部署

uballoc分配器的安装指南，包括已验证环境、构建选项、编译产物及使用方法等，具体请参见[安装指南](#安装指南)。

## 快速入门

uballoc分配器的快速入门，包括环境变量配置、双节点示例运行及性能验证等，具体请参见[快速入门](#快速入门)。

## 文档

| 资源名称 | 资源简介 |
|---------|---------|
| [快速入门](#快速入门) | 介绍uballoc的基本概念、安装部署、环境变量、双节点示例及性能验证，帮助用户快速上手。 |
| [安装指南](#安装指南) | 详细介绍uballoc的已验证环境、CMake选项、编译产物、分发包生成（tarball）、下游消费方式及卸载方式。 |
| [API参考](#api参考) | API分为**基础API**（`init`/`malloc`/`malloc_published`/`free`/`realloc`/`lookup_by_type*`/`shm_new`/`shm_delete`，绝大多数应用只需此组）与**可选/高级API**（`memalign`/`publish`/`unpublish`/`unpublish_by_type`/`lookup_by_address`/`rank`/`total_processes`/`is_owner`/`is_initialized`/`reset`/`finalize`/`enable_*fault_handler`），提供详细说明与使用示例。 |
| [常见问题](#常见问题) | 汇总用户高频关注的行为语义与使用约束，涵盖`realloc`缩容语义、发布/查找的进程生命周期要求、跨进程释放限制等。 |

## 贡献声明

欢迎大家为社区做贡献，如果使用过程中有任何问题或建议，或者需要反馈特性需求和bug报告，可通过issue或pull request提交至代码仓。

## 免责声明

uballoc为底层共享内存原语库，计算流程涉及跨进程内存读写、虚拟地址映射等操作。uballoc不提供和也不发布操作系统，操作系统须用户自行安装，uballoc不承担操作系统的安全责任，用户需要结合自身应用对操作系统安全加固，包括不安装或者剔除不必要的应用等。

## License

本项目采用 [Apache License 2.0](https://www.apache.org/licenses/LICENSE-2.0) 许可证。

```
Copyright 2021-2026 uballoc contributors

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
```

---

# 安装指南

## 已验证环境

为保证您可以顺利安全地使用uballoc，请确保所使用的环境信息在已验证环境范围内。

| 操作系统 | CPU类型 | 编译器 |
|---------|--------|--------|
| openEuler 22.03 LTS SP3 | 鲲鹏920系列处理器（aarch64） | GCC 10.3.1 / 毕昇4.2.0 |
| openEuler 24.03 LTS SP4 | UBSE机器（8节点，每节点1.5TB物理内存） | GCC 12.3.1 |

- uballoc目前仅支持aarch64架构；在其他架构上编译可能失败或运行时异常退出。
- UBShmProvider后端仅在UBSE机器上可用；其他环境请使用`UBALLOC_USE_UBSE=OFF`以采用PosixShmProvider（基于`/dev/shm`）。
- 编译uballoc需要CMake 3.16+与C++17标准库。

## 获取软件包

uballoc当前以源码形式发布，请从代码仓克隆：

```shell
git clone <uballoc-repo-url> uballoc
cd uballoc
```

## 构建选项

**表2** CMake构建选项说明

| 选项 | 默认值 | 说明 |
|------|--------|------|
| `UBALLOC_USE_UBSE` | ON | 使用UBShmProvider作为默认后端（要求安装ubse-client）；OFF时使用PosixShmProvider（标准Linux `/dev/shm`） |
| `UBALLOC_LSE` | ON | 启用ARMv8.1 LSE原子指令 |
| `UBALLOC_LOG` | ON | 启用分布式路径日志（编译期开关，OFF时所有非致命日志编译为no-op） |
| `UBALLOC_BUILD_TESTS` | ON | 构建单元测试 |
| `UBALLOC_BUILD_EXAMPLES` | ON | 构建示例程序 |
| `UBALLOC_RECOVER_CAS` | ON | 启用可检测CAS用于崩溃恢复 |
| `UBALLOC_RECOVER_LOG` | ON | 启用状态日志用于崩溃恢复 |
| `UBALLOC_RECOVER_FLUSH` | OFF | 启用缓存刷写用于崩溃恢复 |
| `UBALLOC_NO_EXTERN_TEMPLATE` | OFF | 用户自定义宏（非CMake选项）；定义后取消`extern template class`声明，恢复header-only模板实例化，用于自定义ShmProvider后端 |

### 构建命令

**默认构建（UBShmProvider，仅UBSE机器可用）**

```shell
cmake -B build && cmake --build build -j
```

**POSIX构建（标准Linux，无ubse依赖）**

```shell
cmake -B build -DUBALLOC_USE_UBSE=OFF && cmake --build build -j
```

## 编译产物

构建成功后，`build/`目录下生成如下产物：

| 产物 | 说明 |
|------|------|
| `libuballoc.so` | uballoc动态库，链接UBShmProvider或PosixShmProvider（取决于`UBALLOC_USE_UBSE`） |
| `ub_example` | 分布式双节点示例（publish/lookup、remote free） |
| `published_example` | 演示`malloc(size, type_id)` + 阻塞lookup |
| `interleave_example` | 演示`malloc_interleaved` + `map_interleaved`：由两个节点逐块交替背书的一段连续区间 |
| `uffd_example` | 演示uffd默认开启与eager attach共存 |
| `fault_handler_example` | 演示SIGSEGV fault handler作为uffd回退 |
| `dynamic_discovery_example` | 演示`UBALLOC_HEAP_ID`驱动的动态成员发现 |
| `distributed_example` | 演示多档位分配、`lookup_by_address`与cross-process remote free |
| `stl_full_shm_example` | 演示`shm_new<T>(pub_tid{})`合并发布STL容器（header+data均在shm） |
| `reclaim_example` | 演示异步内存归还（SYNC/ASYNC两种模式，LIVE→DETACHED→RETURNED全流程，purge立即归还） |
| `uballoc_test` | 单元测试（`ctest`入口） |

## 使用方法

uballoc作为动态库供应用链接使用，可在编译期通过`-rpath`指定链接路径，或运行期通过`LD_LIBRARY_PATH`指定。

### 编译期链接

```shell
g++ -std=c++17 -o my_app my_app.cpp \
    -I<path to uballoc>/include \
    -L<path to uballoc>/build -luballoc \
    -Wl,-rpath=<path to uballoc>/build
```

### 运行期指定路径

```shell
export LD_LIBRARY_PATH=/<path to uballoc>/build:$LD_LIBRARY_PATH
./my_app
```

## 验证uballoc

设置`LD_LIBRARY_PATH`或`rpath`后，可使用`ldd`命令检查是否成功链接uballoc库。正常链接结果如下。

```text
[root@localhost build]# ldd ./ub_example
        linux-vdso.so.1 (0x0000ffff9ee6a000)
        libuballoc.so => /path/to/uballoc/build/libuballoc.so (0x0000ffff9b400000)
        libstdc++.so.6 => /usr/lib64/libstdc++.so.6 (0x0000ffff9b200000)
        libm.so.6 => /usr/lib64/libm.so.6 (0x0000ffff9b150000)
        libgcc_s.so.1 => /usr/lib64/libgcc_s.so.1 (0x0000ffff9b110000)
        libc.so.6 => /usr/lib64/libc.so.6 (0x0000ffff9af60000)
        /lib/ld-linux-aarch64.so.1 (0x0000ffff9ee2d000)
```

## 分发包生成

构建完成后，可通过CPack生成可分发的tarball，供最终用户安装使用。

**生成分发包**

```shell
# POSIX构建（标准Linux）
cmake -B build -DUBALLOC_USE_UBSE=OFF && cmake --build build -j
(cd build && cpack -G TGZ)

# UBSE构建（仅UBSE机器）
cmake -B build && cmake --build build -j
(cd build && cpack -G TGZ)
```

生成产物：`build/uballoc-<version>-linux-<arch>.tar.gz`（如`uballoc-0.6.0-linux-aarch64.tar.gz`，约135KB）。

**分发包内容**

| 路径 | 说明 |
|------|------|
| `lib/libuballoc.so.<version>` | 动态库实际文件（已strip调试符号） |
| `lib/libuballoc.so.<SOVERSION>` | SONAME符号链接（如`libuballoc.so.0`） |
| `lib/libuballoc.so` | 开发符号链接（供`-luballoc`使用） |
| `lib/pkgconfig/uballoc.pc` | pkg-config文件，自动包含正确的Cflags/Libs |
| `lib/cmake/uballoc/` | CMake包配置文件（4个），供`find_package(uballoc)`使用 |
| `include/uballoc.h`、`include/uballoc.hpp`、`include/uballoc/*.hpp` | 全部头文件 |
| `share/uballoc/examples/` | 示例源码（9个`.cpp`）+ 独立`CMakeLists.txt`，供最终用户编译验证 |
| `share/uballoc/scripts/cleanup_shms.sh` | POSIX环境残留shm清理脚本（基于`/dev/shm`文件路径） |
| `share/uballoc/scripts/cleanup_shms_ub.sh` | UBSE环境残留shm清理脚本（基于`ubsectl`自动发现） |
| `share/uballoc/scripts/run_examples.sh` | 双节点批量示例运行脚本。P0本机、P1经SSH远端执行，自动清理残留shm。用法：`./scripts/run_examples.sh [-v] <remote_host>`，`-v`显示详细输出 |

**最终用户安装方式**

```shell
# 解压到任意prefix（推荐 /usr/local 或 /opt/uballoc）
tar xzf uballoc-0.6.0-linux-aarch64.tar.gz --strip-components=1 -C /opt/uballoc
```

**下游应用消费方式（二选一）**

方式一：pkg-config（无需CMake）

```shell
g++ app.cpp $(PKG_CONFIG_PATH=/opt/uballoc/lib/pkgconfig pkg-config --cflags --libs uballoc) -o app
```

方式二：CMake `find_package`

```cmake
# 下游CMakeLists.txt
find_package(uballoc CONFIG REQUIRED)
target_link_libraries(my_app PRIVATE uballoc::uballoc)
```

```shell
cmake -B build -DCMAKE_PREFIX_PATH=/opt/uballoc && cmake --build build
```

> **注**：`uballoc::uballoc`导入目标自动传递C++17标准要求（`cxx_std_17`），下游项目无需显式设置`CMAKE_CXX_STANDARD`。对于POSIX构建，pkg-config/CMake配置不会定义`UBALLOC_USE_UBSE`宏，使`#ifdef UBALLOC_USE_UBSE`为false，正确排除UBSE相关代码。

**编译分发包中的示例**

分发包附带9个示例源码（`share/uballoc/examples/`），可通过以下两种方式编译：

方式一：CMake（推荐）

```shell
cd /opt/uballoc/share/uballoc/examples
cmake -B build -DCMAKE_PREFIX_PATH=/opt/uballoc && cmake --build build -j
```

方式二：pkg-config（无需CMake）

```shell
cd /opt/uballoc/share/uballoc/examples
g++ -std=c++17 distributed_example.cpp \
    $(PKG_CONFIG_PATH=/opt/uballoc/lib/pkgconfig pkg-config --cflags --libs uballoc) \
    -Wl,-rpath,/opt/uballoc/lib -o distributed_example
```

> **注**：示例源码统一使用`#include <uballoc.hpp>`（尖括号），在源码树内构建（`target_link_libraries`传递include路径）与安装后构建（`-I<prefix>/include`）两种场景下均可正确找到头文件。

## 显式模板实例化

V0.6起，库在`src/uballoc_instances.cpp`中显式实例化了后端模板组合，使下游消费方只需include头文件并链接`-luballoc`即可，无需在每个编译单元重新编译模板代码。

**支持的实例化组合**：

| `UBALLOC_USE_UBSE` | 实例化的模板 |
|---------------------|-------------|
| `OFF`（POSIX） | `DistributedShmBackend<PosixShmProvider>` + `GlobalAllocator<DistributedShmBackend<PosixShmProvider>>` |
| `ON`（UBSE） | `DistributedShmBackend<UBShmProvider>` + `GlobalAllocator<DistributedShmBackend<UBShmProvider>>` |

头文件中通过`extern template class`声明抑制下游编译期实例化。实测下游每个编译单元编译时间减少约36%（2.24s→1.44s），目标文件体积减少约85%（1.33MB→199KB）。

**自定义后端**：如果用户使用自定义`ShmProvider`或自定义分配器后端（非上述两种标准组合），需在编译命令中定义`UBALLOC_NO_EXTERN_TEMPLATE`宏，恢复header-only行为：

```shell
g++ -std=c++17 -DUBALLOC_NO_EXTERN_TEMPLATE -I/opt/uballoc/include \
    my_app.cpp -L/opt/uballoc/lib -luballoc -o my_app
```

此宏取消所有`extern template class`声明，使模板在用户代码中按需实例化。

## 卸载方法

直接删除`build/`目录即可卸载uballoc；共享内存对象需通过清理脚本释放：

```shell
# UBShmProvider（ubse）—— 通过 ubsectl 自动发现现存 shm 及其 attacher 节点
./scripts/cleanup_shms_ub.sh                            # 默认 UBALLOC_HEAP_ID=heap
UBALLOC_HEAP_ID=myheap ./scripts/cleanup_shms_ub.sh     # 指定 heap_id

# PosixShmProvider（/dev/shm）
./scripts/cleanup_shms.sh <total_processes> "" <node>
```

---

# 快速入门

本文档帮助用户快速了解uballoc的使用方法及性能验证。

## 安装部署

获取源码并构建的详细步骤请参见[安装指南](#安装指南)，编译产物如下表。

| 库文件 / 可执行文件 | 说明 |
|-------------------|------|
| `libuballoc.so` | uballoc动态库（UBShmProvider或PosixShmProvider） |
| `ub_example` | 双节点publish/lookup与remote free示例 |
| `uffd_example` | uffd默认开启与eager attach共存示例 |
| `dynamic_discovery_example` | `UBALLOC_HEAP_ID`动态成员发现示例 |
| `stl_full_shm_example` | `shm_new<T>(pub_tid{})`合并发布STL容器示例 |
| `uballoc_test` | 单元测试 |

## 环境变量

如[**表3** uballoc环境变量说明](#uballoc环境变量说明)所示，介绍了uballoc支持的环境变量，用户可根据实际需求进行配置。

**表3** uballoc环境变量说明

| 变量名称 | 说明 | 默认值 | 可选值 |
|---------|------|--------|--------|
| `UBALLOC_HEAP_ID` | 自举共享内存的heap标识字符串；未设置时，`init`打印警告并返回（不初始化） | 空（未设置） | 任意非空字符串，如`myheap` |
| `UBALLOC_COHERENCE` | 新建段的一致性契约。**默认由`ub_feature`探测**——`Share(CC)+`（bit 3）→ CC（可缓存）；否则 NC（强一致）。设为`cc`或`nc`可覆盖探测结果。在 Sharing(CC)+ fabric 上 NC（O_SYNC）打开会被设备驱动拒绝，因此 CC 是唯一可用的默认契约。详见[缓存一致性](#缓存一致性)。 | 由`ub_feature`探测 | `cc`/`nc` |
| `UBALLOC_LOG_LEVEL` | 运行期日志等级（不区分大小写）；默认`error`以避免constructor(102)期间触发未初始化的iostream | `error` | `error`/`warn`/`info`/`debug`/`trace` |
| `UBALLOC_LOG` | 编译期日志总开关；OFF时所有非致命日志编译为no-op | `ON`（CMake） | `ON`/`OFF` |
| `UBALLOC_USE_UBSE` | 编译期后端选择；ON采用UBShmProvider，OFF采用PosixShmProvider | `ON`（CMake） | `ON`/`OFF` |
| `UBALLOC_VALIDATE` | 编译期校验断言开关（始终开启，不可关闭） | `ON`（强制） | — |
| `UBALLOC_RECOVER_CAS` | 编译期可检测CAS开关（崩溃恢复） | `ON`（CMake） | `ON`/`OFF` |
| `UBALLOC_RECOVER_LOG` | 编译期状态日志开关（崩溃恢复） | `ON`（CMake） | `ON`/`OFF` |
| `UBALLOC_RECOVER_FLUSH` | 编译期缓存刷写开关（崩溃恢复） | `OFF`（CMake） | `ON`/`OFF` |
| `UBALLOC_LSE` | 编译期ARMv8.1 LSE原子指令开关 | `ON`（CMake） | `ON`/`OFF` |
| `UBALLOC_RECLAIM_MODE` | 内存归还模式：`async`（默认）由后台线程自动归还，`sync`在malloc/free内联触发 | `async` | `async`/`sync` |
| `UBALLOC_RECLAIM_ENABLED` | 内存归还总开关；设为0可完全关闭归还功能 | `1` | `0`/`1` |
| `UBALLOC_RECLAIM_DECAY1_MS` | LIVE→DETACHED超时（毫秒）；段空闲后经过此时间才detach | `5000` | 任意非负整数 |
| `UBALLOC_RECLAIM_DECAY2_MS` | DETACHED→RETURNED超时（毫秒）；段detach后经过此时间才delete归还OS | `60000` | 任意非负整数 |
| `UBALLOC_RECLAIM_SCAN_INTERVAL_MS` | ASYNC模式后台线程定时扫描间隔（毫秒） | `5000` | 任意正整数 |
| `UBALLOC_RECLAIM_STATS` | 内存统计开关；设为0关闭热路径字节计数（零开销） | `1` | `0`/`1` |
| `UBALLOC_RECLAIM_LOG_STATS_INTERVAL` | ASYNC模式`[RECLAIM-STATS]`日志输出间隔（每N轮后台扫描输出一次） | `30` | 任意正整数 |
| `UBALLOC_MAX_TYPE_ID` | 发布注册表容量（type_id 条目数，每条 16 字节）。P0 在 init 时读取并按此容量创建注册表 shm，其余进程沿用 P0 的值。 | `1000000` | 1 – 268435456 |
| `UBALLOC_HEARTBEAT_ENABLED` | 心跳功能总开关；设为 `0` 关闭心跳写入和死节点检测（peer 检测回退至 `kill(pid,0)` 检查） | `1` | `0`/`1` |
| `UBALLOC_HEARTBEAT_INTERVAL_MS` | 心跳计数器递增间隔（毫秒）。每进程由独立后台线程按此间隔递增 bootstrap 槽位中的心跳计数器，供 peer 检测存活状态。必须小于 `UBALLOC_DEAD_PEER_TIMEOUT_MS`，否则自动调整为 2× 间隔。 | `5000` | 任意正整数 |
| `UBALLOC_DEAD_PEER_TIMEOUT_MS` | peer 死亡判定阈值（毫秒）。peer 的心跳计数器停止推进超过此时间后，判定该 peer 已死亡，自动强制释放其借用段，`wait_for_unreferenced` 也在所有 peer 死亡后继续推进。必须大于 `UBALLOC_HEARTBEAT_INTERVAL_MS`。 | `30000` | 任意正整数 |
| `UBALLOC_WAIT_UNREFERENCED_TIMEOUT_MS` | `wait_for_unreferenced` 硬超时（毫秒），独立于心跳检测。`0`（默认）表示不设硬超时，仅依赖心跳检测解阻塞。设为正数时，无论 peer 心跳状态如何，超时后强制继续推进，作为心跳检测的后备保险。 | `0` | 任意非负整数 |

> **CRC 校验超时**：P1 等待 P0 metadata 时，先等待 `ready_flag`（最长 30 秒），再验证 CRC（最长 30 秒重试）。若任一阶段超时，P1 放弃初始化（`init()` 返回失败）。原行为是永久等待。

### 环境变量配置示例

以配置`UBALLOC_HEAP_ID`与`UBALLOC_LOG_LEVEL`为例。

1. 打开`/etc/profile`文件。

    ```shell
    vi /etc/profile
    ```

2. 按`i`进入编辑模式，在`/etc/profile`文件中增加以下内容。

    ```shell
    export UBALLOC_HEAP_ID=myheap
    export UBALLOC_LOG_LEVEL=info
    ```

3. 执行`source`命令使环境变量生效。

    ```shell
    source /etc/profile
    ```

## 加速效果验证

本文以`ub_example`双节点publish/lookup测试为例，说明如何验证uballoc的跨节点共享能力。

### 测试环境

- 处理器：鲲鹏920（aarch64）
- 节点数：2
- 操作系统：openEuler 22.03 LTS SP3
- 编译选项：`UBALLOC_USE_UBSE=OFF`（POSIX本地验证）或`UBALLOC_USE_UBSE=ON`（UBSE机器）
- uballoc版本：0.1.0

### 测试步骤

在两个节点（或两个终端）上分别运行P0与P1：

**节点0：分配并发布**

```shell
UBALLOC_HEAP_ID=ubex ./build/ub_example 0
```

**节点1：发现并验证**

```shell
UBALLOC_HEAP_ID=ubex ./build/ub_example 1
```

> **注**：自V0.6起，`ub_example`仅需1个参数（`app_pid`），不再需要`total_processes`。uballoc通过`UBALLOC_HEAP_ID`自举自动发现成员数。

### 结果对比

**节点0输出**

```text
=== Published Allocator Example ===
Process 0 of 2
  malloc(96, type_id=100)...
  Allocated+published at 0x200000100000
  lookup_by_type_blocking(type_id=101, 10s)...
  Found peer's block: address=0x280000200000 size=96 owner=1
  Peer config: pid=1 values=[1000, 1001, ... 1007]
  Peer data verified OK
  Non-blocking lookup_by_type also found it: OK
  Process 0 complete.
```

**节点1输出**

```text
=== Published Allocator Example ===
Process 1 of 2
  malloc(96, type_id=101)...
  Allocated+published at 0x280000200000
  lookup_by_type_blocking(type_id=100, 10s)...
  Found peer's block: address=0x200000100000 size=96 owner=0
  Peer config: pid=0 values=[0, 1, ... 7]
  Peer data verified OK
  Non-blocking lookup_by_type also found it: OK
  Process 1 complete.
```

### 性能分析

| 指标 | uballoc（固定VA跨进程共享） | 传统socket搬运 | 提升 |
|------|--------------------------|---------------|------|
| 跨节点数据访问延迟 | 单次指针解引用（远端段已加载） | 单次socket send/recv往返 | 数量级降低 |
| 跨节点数据搬运字节 | 0（指针语义等价） | 等同数据量 | 100% |
| 多节点成员发现时延 | 一次自举shm attach | 需外部协调服务 | 显著降低 |

从测试结果可以看出，uballoc通过固定VA与type_id发布/发现机制，使跨节点数据访问无需字节搬运，性能与可扩展性均显著提升。

---

# API参考

## 函数说明

uballoc是专为aarch64架构、Linux操作系统下多进程多节点分布式部署场景设计的C++17共享内存分配器。uballoc使用固定虚拟地址映射、透明大页、userfaultfd与SIGSEGV fault handler等技术，可最大限度地降低多节点间数据搬运开销。

uballoc的API分为两类：

- **基础API**：`init`、`malloc`、`malloc_published`、`free`、`realloc`、`lookup_by_type`、`lookup_by_type_blocking`、`shm_new`/`shm_delete`（含`pub_tid`合并发布重载）。绝大多数应用只需使用这一组API即可完成跨进程共享内存的分配、重分配、发布、发现与释放。
- **可选/高级API**：`memalign`、`publish`、`unpublish`、`unpublish_by_type`、`lookup_by_address`、`rank`、`total_processes`、`is_owner`、`is_initialized`、`reset`、`finalize`、`enable_fault_handler`/`disable_fault_handler`、`enable_userfaultfd`/`disable_userfaultfd`。这些API不是必须的——通常用于对齐分配、手动发布/取消发布、查询集群状态、fault handler回退或完全重置分配器等高级场景。其中`finalize`用于进程退出前显式清理，修复UBSE环境下的ret=20/1005问题（详见[uballoc_finalize](#uballoc_finalize)章节）。

线程ID在首次使用时自动分配，无需显式调用`init_thread`。

下文示例默认包含以下头文件：

```cpp
#include <uballoc.hpp>   // C++ API
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <iostream>
```

## 基础API

本节API是绝大多数应用所需的全部接口：初始化分配器、分配/重分配/释放内存、发布/查找区域、以及在共享内存中构造/析构C++对象。

### uballoc_init

**函数功能**

初始化本进程的分配器。从`UBALLOC_HEAP_ID`环境变量读取heap标识，通过自举共享内存PID表动态发现进程rank与总成员数。无需提前知晓`rank`或`total_processes`。

**契约**：应用程序在使用任何分配器功能（包括直接访问远端共享内存）之前**必须**调用`uballoc_init()`。`uballoc_malloc`/`uballoc_free`/`uballoc_lookup_by_type*`系列函数在首次使用时会自动调用`uballoc_init()`作为安全网，但对于直接访问远端shm的代码，显式调用`uballoc_init()`是推荐模式。

**函数定义**

```cpp
// C++ API
void uballoc::init();

// C API
void uballoc_init(void);
```

**示例**

```shell
export UBALLOC_HEAP_ID=myheap
./worker   # 内部首次调用malloc时自动触发init
```

```cpp
// 在程序入口显式调用一次亦可：
uballoc::init();
```

### uballoc_malloc

**函数功能**

分配`size`字节内存，返回指向分配内存的指针。

**函数定义**

```cpp
void* uballoc::malloc(size_t size);
void* uballoc_malloc(size_t size);
```

**参数说明**

| 参数名 | 描述 | 取值范围 | 输入/输出 |
|--------|------|---------|----------|
| `size` | 申请内存的字节数 | 非负数 | 输入 |

**返回值**

- 成功：返回指向分配内存的指针。
- 失败：返回`nullptr`。

**示例**

```cpp
void MallocExample() {
    int8_t* res = static_cast<int8_t*>(uballoc::malloc(64));
    if (res == nullptr) {
        std::cerr << "res is null" << std::endl;
    } else {
        std::cout << "malloc pointer address: " << res << std::endl;
        uballoc::free(res);
    }
}
```

### uballoc_malloc_published

**函数功能**

分配`size`字节内存并通过CAS将指针发布到`type_id`槽位，一次完成分配与发布。

**函数定义**

```cpp
void* uballoc::malloc(size_t size, uint32_t type_id);
void* uballoc_malloc_published(size_t size, uint32_t type_id);
```

**参数说明**

| 参数名 | 描述 | 取值范围 | 输入/输出 |
|--------|------|---------|----------|
| `size` | 申请内存的字节数 | 非负数 | 输入 |
| `type_id` | 应用自定义的类型ID | 0..2^32-1 | 输入 |

**返回值**

- 成功：返回已发布的指针。
- 失败：返回`nullptr`（分配或发布失败时，已分配内存会被`free`）。

**示例**

```cpp
constexpr uint32_t TYPE_DATA = 200;

struct alignas(64) DataBlock {
    std::atomic<uint32_t> ready;
    uint32_t rank;
    char message[64];
};

void PublishExample() {
    DataBlock* block = static_cast<DataBlock*>(
        uballoc::malloc(sizeof(DataBlock), TYPE_DATA));
    if (!block) {
        std::cerr << "malloc(size, type_id) failed" << std::endl;
        return;
    }
    block->ready.store(0, std::memory_order_relaxed);
    block->rank = 0;
    std::snprintf(block->message, sizeof(block->message), "Hello from P0");
    block->ready.store(1, std::memory_order_release);
    // ... peer会通过lookup_by_type_blocking(TYPE_DATA, ...)发现此块 ...
    uballoc::free(block);
}
```

> **数据就绪性竞态说明**：指针在调用方初始化内存之前即被发布。调用方应在发布区域内放置原子`ready`标志位，在`malloc(size, type_id)`返回后置位；查找方应在`lookup_by_type_*`返回后自旋等待`ready`。

### uballoc_free

**函数功能**

释放已分配的内存。支持跨线程、跨进程释放（由内部`owner_process`路由至对应后端）。

**函数定义**

```cpp
void uballoc::free(void* ptr);
void uballoc_free(void* ptr);
```

**参数说明**

| 参数名 | 描述 | 取值范围 | 输入/输出 |
|--------|------|---------|----------|
| `ptr` | 指向需释放内存的指针 | 非空 | 输入 |

**示例**

同`uballoc_malloc`函数示例。

### uballoc_realloc

**函数功能**

将`old_pointer`指向的内存重分配为`new_size`字节。当`new_size > old_size`（扩容）时，分配新块、拷贝数据、释放旧块；当`new_size <= old_size`（缩容或等尺寸）时，直接返回原指针，不分配新内存也不释放旧块——此为标准C `realloc`语义（与glibc、jemalloc、mimalloc一致）。

**函数定义**

```cpp
void* uballoc::realloc(void* ptr, size_t size);
void* uballoc_realloc(void* ptr, size_t size);
```

**参数说明**

| 参数名 | 描述 | 取值范围 | 输入/输出 |
|--------|------|---------|----------|
| `ptr` | 指向需重新分配的旧内存指针 | 非空 | 输入 |
| `size` | 重新申请内存的字节数 | 非负数 | 输入 |

**返回值**

- 成功：返回指向分配内存的指针。扩容时为新分配的指针（`!= ptr`），缩容或等尺寸时为原指针（`== ptr`）。
- 失败：返回`nullptr`。

### uballoc_lookup_by_type

**函数功能**

非阻塞查找`type_id`对应的发布信息。

**函数定义**

```cpp
uballoc::PublishedInfo uballoc::lookup_by_type(uint32_t type_id);
int uballoc_lookup_by_type(uint32_t type_id, uballoc_published_info_t* out);
```

**参数说明**

| 参数名 | 描述 | 取值范围 | 输入/输出 |
|--------|------|---------|----------|
| `type_id` | 待查找的类型ID | 0..2^32-1 | 输入 |
| `out`（C API） | 输出参数，写入发布信息结构体 | 非空 | 输出 |

**返回值（C API）**

- 成功：0。
- 未找到：非0。

### uballoc_lookup_by_type_blocking

**函数功能**

阻塞式查找`type_id`对应的发布信息，每100ms轮询一次，直到找到或超时。

**函数定义**

```cpp
uballoc::PublishedInfo uballoc::lookup_by_type_blocking(uint32_t type_id, int timeout_ms);
int uballoc_lookup_by_type_blocking(uint32_t type_id, int timeout_ms, uballoc_published_info_t* out);
```

**参数说明**

| 参数名 | 描述 | 取值范围 | 输入/输出 |
|--------|------|---------|----------|
| `type_id` | 待查找的类型ID | 0..2^32-1 | 输入 |
| `timeout_ms` | 超时时长（毫秒）；负值表示无限等待 | 任意整数 | 输入 |
| `out`（C API） | 输出参数，写入发布信息结构体 | 非空 | 输出 |

**返回值（C API）**

- 成功：0。
- 超时：非0。

**示例**

```cpp
constexpr uint32_t TYPE_PEER = 101;

auto info = uballoc::lookup_by_type_blocking(TYPE_PEER, 10000);
if (info.owner_process < 0) {
    std::cerr << "Timeout: peer did not publish type " << TYPE_PEER << std::endl;
    return;
}
std::cout << "Found peer at " << info.address
          << " size=" << info.size
          << " owner=" << info.owner_process << std::endl;
```

> **进程生命周期要求**：发布方进程在消费方查找期间必须保持存活。发布方退出时，其析构函数会清理自举槽位并释放共享内存，此后消费方将无法发现该发布。若发布方在消费方查找前退出，`lookup_by_type_blocking`将超时返回`owner_process == -1`。调用方应始终检查`owner_process >= 0`并处理超时。推荐的发布/消费模式见[常见问题：发布方何时可以退出？](#发布方何时可以退出)。

**`uballoc_published_info_t`结构体定义**

```c
typedef struct {
    void*    address;        /* 指向发布内存的指针 */
    size_t   size;           /* 发布分配的字节数 */
    uint32_t type_id;        /* 应用自定义的类型ID */
    int      owner_process;  /* 所有者进程ID；未找到时为-1 */
} uballoc_published_info_t;
```

### shm_new / shm_delete

**函数功能**

在共享内存中构造/析构C++对象，等价于`new`/`delete`但基于uballoc分配。`shm_new`提供两个重载：纯分配+构造（无发布），以及分配+构造+发布（通过`pub_tid`参数区分）。

**`pub_tid`包装类型**

`pub_tid`是一个distinct user-defined type，用于在重载决议中无歧义地区分"publish版"与"non-publish版"`shm_new`。它包装一个`uint32_t type_id`，构造函数为`explicit`，避免与构造参数冲突。

```cpp
struct pub_tid {
    uint32_t value;
    explicit constexpr pub_tid(uint32_t v) noexcept : value(v) {}
};
```

**函数定义**

```cpp
// 分配 + 构造（无发布）
template <typename T, typename... Args>
T* shm_new(Args&&... args);

// 分配 + 构造 + 发布（合并API，取代两步式shm_new + publish）
template <typename T, typename... Args>
T* shm_new(pub_tid type_id, Args&&... args);

// 析构 + 释放（不自动取消发布；如需取消发布请先调用unpublish）
template <typename T>
void shm_delete(T* p);
```

**示例：纯分配（无发布）**

```cpp
struct MyConfig {
    uint32_t version;
    uint32_t flags;
    uint64_t values[8];
};

MyConfig* cfg = uballoc::shm_new<MyConfig>();
cfg->version = 1;
// ... 跨进程通过固定VA访问cfg ...
uballoc::shm_delete(cfg);
```

**示例：分配+发布（合并API）**

```cpp
constexpr uint32_t TYPE_CONFIG = 42;

// 一次完成分配+构造+发布，取代两步式：
//   auto* cfg = uballoc::shm_new<MyConfig>();
//   uballoc::publish(cfg, sizeof(MyConfig), TYPE_CONFIG);
auto* cfg = uballoc::shm_new<MyConfig>(uballoc::pub_tid{TYPE_CONFIG});
cfg->version = 1;
// ... peer通过lookup_by_type_blocking(TYPE_CONFIG, ...)发现cfg ...
uballoc::unpublish(cfg);    // 先取消发布
uballoc::shm_delete(cfg);  // 再析构+释放
```

> **数据就绪性竞态说明**：与`malloc(size, type_id)`相同，指针在调用方初始化内存之前即被发布。调用方应在对象内放置原子`ready`标志位，在`shm_new`返回后置位；查找方应在`lookup_by_type_*`返回后自旋等待`ready`。
>
> **限制**：`shm_new`/`shm_delete`不支持数组形式，不支持`nothrow`重载。`shm_delete`不自动取消发布——若对象已通过`pub_tid`发布，需先调用`unpublish(ptr)`再`shm_delete(ptr)`。

## 可选/高级API

本节API不是必须的，绝大多数应用无需使用。仅在以下场景按需调用：

- 需要对齐分配（`memalign`）；
- 需要手动控制发布/取消发布时机（`publish`/`unpublish`）；
- 需要按地址反查发布信息（`lookup_by_address`）；
- 需要查询集群状态（`rank`/`total_processes`/`is_owner`/`is_initialized`）；
- 需要完全重置分配器（`reset`）；
- 需要立即归还空闲段给OS（`purge`）或查询内存统计（`return_stats`）；
- uffd不可用时手动启用SIGSEGV fault handler作为回退（`enable_fault_handler`）。

### uballoc_memalign

**函数功能**

按`alignment`对齐要求分配`size`字节内存。

**函数定义**

```cpp
void* uballoc::memalign(size_t size, size_t alignment);
void* uballoc_memalign(size_t size, size_t alignment);
```

**参数说明**

| 参数名 | 描述 | 取值范围 | 输入/输出 |
|--------|------|---------|----------|
| `size` | 申请内存的字节数 | 非负数 | 输入 |
| `alignment` | 对齐字节数，需为2的幂 | 2的幂 | 输入 |

### uballoc_publish

**函数功能**

将已分配的指针发布到`type_id`槽位。与`malloc(size, type_id)`相比，本函数用于在调用方需要先初始化内存后再发布的场景。

**函数定义**

```cpp
int uballoc::publish(void* ptr, size_t size, uint32_t type_id);
```

**参数说明**

| 参数名 | 描述 | 取值范围 | 输入/输出 |
|--------|------|---------|----------|
| `ptr` | 已分配的内存指针 | 非空 | 输入 |
| `size` | 已分配内存的字节数 | 非负数 | 输入 |
| `type_id` | 应用自定义的类型ID | 0..2^32-1 | 输入 |

**返回值**

- 成功：返回`slot index`（≥0）。
- 失败：返回负数（如该`type_id`已被其他进程占用）。

### uballoc_unpublish

**函数功能**

将`ptr`从对应的`type_id`槽位中移除。

**函数定义**

```cpp
bool uballoc::unpublish(void* ptr);
bool uballoc::unpublish(void* ptr, int owner_pid);
```

**参数说明**

| 参数名 | 描述 | 取值范围 | 输入/输出 |
|--------|------|---------|----------|
| `ptr` | 待取消发布的内存指针 | 非空 | 输入 |
| `owner_pid`（可选） | 已知的所有者进程ID；省略时自动推导 | -1..MAX_PROCESSES-1 | 输入 |

**返回值**

- 成功：`true`。
- 失败：`false`（指针未发布或owner_pid不匹配）。

### uballoc_lookup_by_address

**函数功能**

按地址反查发布信息：给定一个共享内存指针，返回其所属的`type_id`、`owner_process`与分配大小。常用于调试或验证跨进程指针归属。

**函数定义**

```cpp
uballoc::PublishedInfo uballoc::lookup_by_address(void* ptr);
```

> **注**：仅C++ API。

**参数说明**

| 参数名 | 描述 | 取值范围 | 输入/输出 |
|--------|------|---------|----------|
| `ptr` | 待反查的共享内存指针 | 非空 | 输入 |

**返回值**

返回`PublishedInfo`结构体。若指针不属于任何已发布区域，`owner_process`字段为-1。

### uballoc_rank

**函数功能**

返回本进程在uballoc集群中的逻辑rank（0-based）。rank由自举共享内存PID表在`init()`时动态分配，与OS进程ID（`getpid()`）相互独立。

**函数定义**

```cpp
int uballoc::rank();
```

> **注**：仅C++ API。C API未暴露此函数。

**返回值**

- 当前进程的rank（0..MAX_PROCESSES-1）。

### uballoc_total_processes

**函数功能**

返回集群总进程数。在动态发现路径下，返回`MAX_PROCESSES`（默认256）；在显式配置路径下，返回构造时传入的`total_processes`。

**函数定义**

```cpp
int uballoc::total_processes();
```

> **注**：仅C++ API。

### uballoc_is_owner

**函数功能**

判断本进程是否为heap的owner（rank为0的进程）。

**函数定义**

```cpp
bool uballoc::is_owner();
```

> **注**：仅C++ API。owner负责创建bootstrap shm与全局元数据段。

### uballoc_is_initialized

**函数功能**

判断分配器是否已初始化（`init()`已调用且成功）。

**函数定义**

```cpp
bool uballoc::is_initialized();
```

> **注**：仅C++ API。

### uballoc_reset

**函数功能**

完全清理并重置分配器状态。执行`stop_heartbeat_thread()`→`reclaim_thread_->stop()`→`uffd_uninstall()`→`fh_uninstall()`→`detach_all_regions()`→`clear_bootstrap_slot()`→`release_bootstrap_borrow()`→`unmap_bootstrap_mapping()`→`wait_for_unreferenced()`→`unlink_node_shms()`→`release_reservation()`，然后调用`soft_reset()`清空内存状态。fork子进程应使用`soft_reset()`而非`reset()`。

**函数定义**

```cpp
// C++ API
void uballoc::reset();

// C API
void uballoc_reset(void);
```

### uballoc_finalize

**函数功能**

在进程退出前显式清理分配器状态。语义上是`reset()`的包装，但修复了UBSE环境下的两个关键问题：

1. **修复OBMM 1005（`OBMM_OP_FAILED`）**：`reset()`在停掉`HeartbeatThread`/`ReclaimThread`之后、任何 detach 之前调用`uffd_uninstall()`/`fh_uninstall()`（`uffd_uninstall`会在`shm_detach_by_name`之前munmap掉`g_uffd_ctor_bs_mmap`），避免OBMM驱动因设备-backed shm上仍有active mmap而拒绝detach（1005）。先停线程再卸载handler是为了保留安全网——这两个线程可能触发跨进程 shm 操作（如`check_remote_segments` attach 对端 metadata），UBSE 驱动会作为副作用销毁已映射VMA，若此时handler已卸载则进程硬崩溃。`uffd_uninstall`/`fh_uninstall`是幂等的（`g_uffd_active`/`g_fh_active`早退守卫），`reset()`末尾`soft_reset()`里的二次调用是no-op。

2. **规避ret=20（`IPC_CONNECTION_FAILED`）**：UBSE SDK通过`__cxa_atexit`/`__cxa_finalize`在进程静态析构阶段销毁内部IPC状态，而`~GlobalAllocator`析构也在该阶段调用UBSE IPC。由于LIFO顺序和`__cxa_finalize`机制，`~GlobalAllocator`执行时SDK已死，`shm_detach`/`shm_unlink`返回ret=20，导致`wait_for_unreferenced`死循环或残留shm。`finalize()`在`main()` return前显式调用——此时SDK状态还活着，所有IPC调用成功，析构阶段因`initialized_`已被清成false而早退，不再触发UBSE IPC。

**何时使用**

- **UBSE 构建（`-DUBALLOC_USE_UBSE=ON`）：必须调用**。在 `main()` 的所有退出路径（含 `_exit`/错误退出）返回前调用 `uballoc::finalize()`（C++）或 `uballoc_finalize()`（C）。省略它会导致进程退出时挂起或残留 shm，这些 shm 阻塞后续分配，直到 UBSE 守护进程重启。原因是 UBSE SDK 在静态析构阶段销毁内部 IPC 状态，而 `~GlobalAllocator` 析构也在该阶段调用 UBSE IPC —— SDK 此时已死，IPC 调用失败。
- **POSIX 后端：可选**。析构路径工作正常，`finalize()` 仅为一致性与可移植性建议调用。

C++ 调用方：在所有 `return` 前加 `uballoc::finalize();`。C 调用方：加 `uballoc_finalize();`。

**函数定义**

```cpp
// C++ API
void uballoc::finalize();

// C API
void uballoc_finalize(void);
```

### uballoc_enable_fault_handler

**函数功能**

启用SIGSEGV-based lazy-attach handler作为uffd的回退机制。handler在缺页时通过预登记的设备fd加载远端段，缺页指令重放后成功执行。

**函数定义**

```cpp
bool uballoc::enable_fault_handler();
bool uballoc_enable_fault_handler(void);
```

**返回值**

- 成功：`true`。
- 失败：`false`（如备用栈分配失败）。

> **注意**：自V0.4起，uffd为默认开启。仅在uffd不可用（`ENOSYS`或`EPERM`）时，应用需要手动启用fault handler作为回退。

### uballoc_disable_fault_handler

**函数功能**

停用fault handler，恢复前序SIGSEGV handler，清空段注册表。在`reset()`/`soft_reset()`中自动调用，多次调用安全。

**函数定义**

```cpp
void uballoc::disable_fault_handler();
void uballoc_disable_fault_handler(void);
```

### uballoc_enable_userfaultfd

**函数功能**

启用userfaultfd-based lazy-attach handler。优先尝试uffd，失败时回退至SIGSEGV handler。uffd handler在独立线程的普通上下文中运行，可调用`ubs_mem_shm_attach`（socket/malloc/connect）。

**函数定义**

```cpp
bool uballoc::enable_userfaultfd();
bool uballoc_enable_userfaultfd(void);
```

**返回值**

- 成功：`true`。
- 失败：`false`。

> **注意**：自V0.4起，本函数在构造器优先级102处自动调用，应用通常无需显式调用。

### uballoc_disable_userfaultfd

**函数功能**

停用uffd handler：停止handler线程、关闭uffd fd、将预留区域`mprotect`回`PROT_NONE`。在`reset()`/`soft_reset()`与`~DistributedShmBackend()`中自动调用，多次调用安全。

**函数定义**

```cpp
void uballoc::disable_userfaultfd();
void uballoc_disable_userfaultfd(void);
```

### uballoc_purge

**函数功能**

立即归还所有空闲段给操作系统，跳过decay1/decay2定时器。对LIVE且`live_slab_count==0`的段执行detach+delete一步到位，对DETACHED段执行delete。适用于应用主动释放大批内存后需要立即归还的场景（如批处理任务间歇期）。

**函数定义**

```cpp
// C++ API
void uballoc::purge();

// C API
void uballoc_purge(void);
```

**示例**

```cpp
// 分配并释放大批内存
std::vector<void*> ptrs;
for (int i = 0; i < 10000; ++i) ptrs.push_back(uballoc::malloc(1024));
for (void* p : ptrs) uballoc::free(p);
ptrs.clear();

// 立即归还空闲段给OS，不等decay定时器
uballoc::purge();
```

### uballoc_return_stats

**函数功能**

查询内存归还统计信息，包括段状态快照、累计转换计数、字节级内存流转统计等。

**函数定义**

```cpp
// C++ API
uballoc::ReturnStats uballoc::return_stats();

// C API
void uballoc_return_stats(uballoc_return_stats_t *out);
```

**参数说明（C API）**

| 参数名 | 描述 | 取值范围 | 输入/输出 |
|--------|------|---------|----------|
| `out` | 输出参数，写入统计信息结构体 | 非空 | 输出 |

**`ReturnStats`结构体定义（C++）**

```cpp
struct ReturnStats {
    size_t segments_live;
    size_t segments_detached;
    size_t segments_returned;
    size_t total_detached_count;
    size_t total_returned_count;
    uint64_t requested_from_os_bytes;
    uint64_t returned_to_os_bytes;
    uint64_t allocated_to_app_bytes;
    uint64_t freed_from_app_bytes;
    double fragmentation_ratio;
};
```

**`uballoc_return_stats_t`结构体定义（C API）**

```c
typedef struct {
    size_t segments_live;
    size_t segments_detached;
    size_t segments_returned;
    size_t total_detached_count;
    size_t total_returned_count;
    uint64_t requested_from_os_bytes;
    uint64_t returned_to_os_bytes;
    uint64_t allocated_to_app_bytes;
    uint64_t freed_from_app_bytes;
    double   fragmentation_ratio;
} uballoc_return_stats_t;
```

**字段说明**

| 字段 | 含义 |
|------|------|
| `segments_live` | 当前 LIVE 段数（正在使用） |
| `segments_detached` | 当前 DETACHED 段数（待归还） |
| `segments_returned` | 当前 RETURNED 段数（已归还 OS） |
| `total_detached_count` | 累计 detach 次数 |
| `total_returned_count` | 累计归还次数 |
| `requested_from_os_bytes` | 累计从 OS 申请的字节数 |
| `returned_to_os_bytes` | 累计归还 OS 的字节数 |
| `allocated_to_app_bytes` | 累计分配给应用的字节数 |
| `freed_from_app_bytes` | 累计应用释放的字节数 |
| `fragmentation_ratio` | 碎片率，= `(requested - returned) / (allocated - freed)`，>1.0 表示有碎片 |

**示例（C++）**

```cpp
auto stats = uballoc::return_stats();
std::cout << "frag_ratio=" << stats.fragmentation_ratio
          << " live=" << stats.segments_live
          << " detached=" << stats.segments_detached
          << " returned=" << stats.segments_returned
          << std::endl;
```

**示例（C）**

```c
uballoc_return_stats_t s;
uballoc_return_stats(&s);
printf("frag_ratio=%.2f live=%lu detached=%lu returned=%lu\n",
       s.fragmentation_ratio, s.segments_live, s.segments_detached, s.segments_returned);
```

> **注**：通过`UBALLOC_RECLAIM_STATS=0`可关闭字节级统计（热路径零开销）。

---

### uballoc_usable_size

查询分配的可用大小。

**C API:**

```c
size_t uballoc_usable_size(void *pointer);
```

**C++ API:**

```cpp
size_t uballoc::usable_size(void* ptr);
```

| 参数名 | 描述 | 取值范围 | 输入/输出 |
|--------|------|---------|----------|
| `pointer` | 由`uballoc_malloc`返回的指针 | 非空 | 输入 |

返回值：分配的可用大小（≥ 请求大小，因内部碎片可能更大）。对于NULL或无法识别的指针返回0。

**用途**：
- **right-sizing**：如果`usable_size(ptr) >= new_size`，无需调用`realloc`，可直接使用多余空间
- **碎片评估**：`usable_size`与请求大小的差异反映内部分配碎片

**示例**

```cpp
void* p = uballoc::malloc(63);   // 请求63B，分配64B
size_t us = uballoc::usable_size(p);  // us = 64
// 如果后续需要64B，usable_size(64) >= 64，无需realloc
uballoc::free(p);
```

---

### uballoc_defrag_hints

获取低占用率内存区域中的活跃分配列表，用于应用协作式碎片整理。

**C API:**

```c
size_t uballoc_defrag_hints(double threshold,
                            uballoc_defrag_hint_t *out,
                            size_t max_hints);
```

**C++ API:**

```cpp
std::vector<uballoc::DefragHint> uballoc::defrag_hints(double threshold);
```

| 参数名 | 描述 | 取值范围 | 输入/输出 |
|--------|------|---------|----------|
| `threshold` | 内存区域占用率阈值 | 0.0~1.0 | 输入 |
| `out` (C API) | 输出数组 | 非空 | 输出 |
| `max_hints` (C API) | 输出数组容量 | >0 | 输入 |

返回值：C API返回写入`out`的hint数量；C++ API返回`std::vector<DefragHint>`。

**`uballoc_defrag_hint_t` / `uballoc::DefragHint` 结构体定义**

```c
typedef struct {
    void*  ptr;        /* 需要搬迁的分配指针 */
    size_t size;        /* 分配的可用大小 */
    double occupancy;   /* 所在内存区域的占用率(0.0~1.0) */
} uballoc_defrag_hint_t;
```

| 字段 | 含义 |
|------|------|
| `ptr` | 需要搬迁的分配指针 |
| `size` | 分配的可用大小（等同`usable_size`的返回值） |
| `occupancy` | 该分配所在内存区域的block占用率，0.0=全空，1.0=全满。低于`threshold`的分配才会被返回 |

**碎片整理工作流（Redis activedefrag模式）**

1. 调用`return_stats`查碎片率`fragmentation_ratio`
2. 碎片率超阈值时调用`defrag_hints(0.5)`获取低占用区域的活跃分配
3. 对每个hint执行搬迁：`malloc(size)` + `memcpy` + 修复引用 + `free(old_ptr)`
4. 搬迁后调用`purge()`回收空内存区域，碎片率下降

**示例**

```cpp
auto stats = uballoc::return_stats();
double frag = stats.fragmentation_ratio;

if (frag > 1.5) {  // 碎片率 > 1.5，启动整理
    auto hints = uballoc::defrag_hints(0.5);  // 占用率 < 50% 的区域
    for (auto& h : hints) {
        void* neu = uballoc::malloc(h.size);
        memcpy(neu, h.ptr, h.size);
        /* 修复所有指向 h.ptr 的指针 → neu */
        uballoc::free(h.ptr);
    }
    uballoc::purge();  // 回收空区域
}
```

> **注**：
> - 分配器不搬迁数据，因为C/C++分配器不知道指针引用关系。应用必须自行修复引用。
> - `defrag_hints` 应在无并发分配/释放时调用（如应用主线程的维护周期），避免读取到正在被其他线程修改的内存状态。
> - `defrag_hints` 返回的指针可能包含其他进程通过跨进程分配创建的块。应用在搬迁时需确保对跨进程引用的块进行协调（publish/unpublish）。

---

### uballoc_cache_writeback

清理覆盖 `[pointer, pointer+len)` 的 cache 行到 Point of Coherency（ARMv8: `dc cvac` + `dsb sy`），使对端读者在调用 `uballoc_cache_invalidate` 后能观察到新数据。用于在 CC（可缓存）跨节点段上发布写入。

**C API：**

```c
bool uballoc_cache_writeback(void *pointer, size_t len);
```

**C++ API：**

```cpp
bool uballoc::cache_writeback(void* ptr, size_t len);
```

| 参数 | 说明 | 范围 | 输入/输出 |
|------|------|------|----------|
| `pointer` | 指向 CC 段的指针 | 非 NULL | 输入 |
| `len` | 要清理的字节数 | > 0 | 输入 |

返回值：成功返回 `true`，被拒绝返回 `false`（NC 段、外部指针、NULL、零长度或未初始化）。

**协议：** 在 release store **之后**调用（`写数据 → store 标志 → cache_writeback`），确保新写入的发布标志随 payload 一起刷到 PoC。在 store 之前调用 writeback 会使标志留在 cache 中，对端不可见。

**安全门：** `pointer` 所在段必须是 CC 段。NC 段被拒绝（返回 `false`）——NC 已强一致，显式维护既无必要也不安全（node-killer 教训）。POSIX 上为 no-op（CC 标志在 POSIX 上是 no-op，所有段恒 NC）。

---

### uballoc_cache_invalidate

清理+失效覆盖 `[pointer, pointer+len)` 的 cache 行（ARMv8: `dc civac` + `dsb sy`），使下次读取从 Point of Coherency 重新加载。与写方的 `uballoc_cache_writeback` 配对。

**C API：**

```c
bool uballoc_cache_invalidate(void *pointer, size_t len);
```

**C++ API：**

```cpp
bool uballoc::cache_invalidate(void* ptr, size_t len);
```

| 参数 | 说明 | 范围 | 输入/输出 |
|------|------|------|----------|
| `pointer` | 指向 CC 段的指针 | 非 NULL | 输入 |
| `len` | 要失效的字节数 | > 0 | 输入 |

返回值：成功返回 `true`，被拒绝返回 `false`（NC 段、外部指针、NULL、零长度或未初始化）。

**重要约束：** ARMv8 `dc civac` 先清理脏行到 PoC，再失效。调用方**不得**在上次 `cache_writeback` 之后写入 `[pointer, pointer+len)`（或与该范围共享 64B cache 行的任何字节）——否则清理步骤会把调用方的陈旧脏副本写回 PoC，覆盖写方刚发布的数据（"lost update"）。将对端会修改的字段（如自旋锁）与只读 payload 字段分到不同 64B cache 行。

**安全门：** 同 `uballoc_cache_writeback`——仅 CC 段，NC 段被拒绝。

---

# 常见问题

本节汇总用户高频关注的行为语义与使用约束，帮助避免常见误区。

## `realloc`缩容时是否分配新内存并释放旧块？

**不会。** 当`new_size <= old_size`（缩容或等尺寸）时，`realloc`直接返回原指针，不分配新内存、不拷贝数据、不释放旧块。此行为与标准C `realloc`一致（glibc、jemalloc、mimalloc均如此实现）。

缩容返回原指针意味着：原slab slot/huge slot的 excess 空间不会被回收，该slot仍按原尺寸占用。如需释放原slot以供其他进程或线程复用，请显式执行`malloc(new_size)` + `memcpy` + `free(old_ptr)`。

扩容（`new_size > old_size`）时，`realloc`分配新块、拷贝数据、释放旧块，返回新指针（`!= old_ptr`）。

**Huge分配的realloc特殊行为：**

Huge分配的`class_size`返回`slot_count * SLAB_SIZE`（SLAB_SIZE=2MB），而非实际请求的分配大小。例如，请求5MB的Huge分配占用3个slot，`class_size`为6MB。

这意味着：

- **`new_size` <= `class_size`（即使`new_size` > 原始请求大小）**：视为缩容，返回原指针。例如，原分配5MB（`class_size`=6MB），`realloc`到6MB → 6MB <= 6MB → 返回原指针，不分配新块。多余的slot空间（6MB - 6MB = 0MB）被浪费。

- **`new_size` > `class_size`**：视为扩容，分配新块、拷贝数据、释放旧块，返回新指针（`!= old_ptr`）。由于旧slot在`allocate`时仍被占用（CAS已claim），新分配必然落在不同slot，因此`new_ptr != old_ptr`。

因此，对Huge分配调用`realloc`时，新旧指针可能相同（缩容时）也可能不同（扩容时），取决于`new_size`与`class_size`（而非原始请求大小）的比较结果。

## 进程间协调与退出时机

### 核心原则

**拥有共享内存的进程在退出（或调用`finalize()`）前，必须确保其他进程已完成对该数据的所有访问。** 违反此原则会导致数据不可访问（查找超时）或进程崩溃（SIGBUS）。

### 两个阶段，两种后果

进程间共享数据的典型生命周期分为两个阶段，每个阶段都有退出过早的后果：

**阶段一：查找阶段** — 消费方通过`lookup_by_type_blocking`发现发布方的数据。

发布方进程退出时，其析构函数会清理自举槽位（bootstrap slot）并释放共享内存元数据。此后消费方无法发现该发布方，`lookup_by_type_blocking`超时返回`owner_process == -1`。

**阶段二：访问阶段** — 消费方读取、修改数据，或对容器调用`shm_delete`。

在UBSE多节点环境下，进程退出时调用`shm_detach_by_name`释放共享内存，UBSE设备会**失效（invalidate）所有节点上该shm的映射**。如果其他进程仍在访问该数据（例如STL容器析构遍历树节点），映射被失效，访问触发**SIGBUS**。

```
P0 (节点A)                        P1 (节点B)
──────────                        ──────────
                                  发布数据 → 等待消费方确认
查找数据 ← ─ ─ ─ ─ ─ ─ ─ ─ ─ ─ ─ 
读取/修改数据 → 信号"完成"         ← 阶段一：发布方不能在此前退出
                                  （否则查找超时）
                                  
验证数据 → shm_delete → ...        退出 → shm_detach_by_name()
  (析构遍历P1数据段中的树节点)        → UBSE使所有节点映射失效 ✗
P0访问失效页面 → SIGBUS ✗          ← 阶段二：P1不能在此前退出
                                  （否则SIGBUS）
```

### 关键机制说明

1. **`shm_detach_by_name`是失效操作**：不仅释放本节点的borrow，还会使所有跨节点映射失效。这是UBSE设备的机制，不是uballoc的行为。POSIX上此函数为no-op，映射不受影响。
2. **懒加载（uffd）导致引用计数不可靠**：消费方可能尚未访问数据（uffd handler尚未attach），引用计数为0。发布方无法通过引用计数判断消费方是否仍在使用，必须等待明确信号。
3. **`shm_delete`访问跨进程数据**：当P0对P1修改过的STL容器调用`shm_delete`时，析构函数遍历容器内部结构（树节点、数组缓冲区），这些数据位于P1的数据段中。P1必须存活到P0的`shm_delete`完成。
4. **进程退出时的自动清理也会使映射失效**：UBSE在进程退出时自动释放所有borrow（auto-cleanup），此操作同样会使跨节点映射失效。因此仅推迟`shm_detach_by_name`的调用无法解决问题。

### 推荐模式

**模式一：双方sleep（简单，推荐用于测试）**

```cpp
// P1: 通知完成后sleep
uballoc::publish(reinterpret_cast<void*>(1), 0, TYPE_P1_DONE);
sleep(2);  // 保持存活，让P0完成shm_delete
uballoc::finalize();  // 显式清理——避免ret=20/1005
return 0;

// P0: 收到通知后执行shm_delete，然后sleep
auto done = uballoc::lookup_by_type_blocking(TYPE_P1_DONE, 30000);
// ... 验证数据 ...
uballoc::shm_delete(vec);  // 析构遍历P1数据段（P1仍存活）
sleep(2);  // 保持存活，让P1的cleanup在P0退出后运行
uballoc::finalize();
return 0;
```

此模式在`stl_full_shm_example.cpp`中验证通过。

**模式二：显式完成握手（更健壮）**

```cpp
// P1: 通知完成 → 等待P0的"shm_delete完成"信号
uballoc::publish(&done_flag, sizeof(done_flag), TYPE_P1_DONE);
// 等待P0确认shm_delete完成
auto p0_done = uballoc::lookup_by_type_blocking(TYPE_P0_DELETE_DONE, 30000);
uballoc::finalize();
return 0;

// P0: 收到P1完成 → shm_delete → 通知P1可以退出
auto done = uballoc::lookup_by_type_blocking(TYPE_P1_DONE, 30000);
// ... 验证数据 ...
uballoc::shm_delete(vec);
uballoc::publish(&done_flag, sizeof(done_flag), TYPE_P0_DELETE_DONE);
uballoc::finalize();
return 0;
```

**模式三：发布/消费ready标志（适用于简单数据传递）**

适用于发布方仅传递原始数据（非STL容器）的场景：

```cpp
// 发布方
auto* cfg = static_cast<ShareBlock*>(uballoc::malloc(sizeof(ShareBlock), type_id));
cfg->ready.store(1, std::memory_order_release);
while (cfg->ready.load(std::memory_order_acquire) != 2) { ::usleep(1000); }
uballoc::free(cfg);  // 安全释放

// 消费方
auto info = uballoc::lookup_by_type_blocking(type_id, 10000);
auto* cfg = static_cast<ShareBlock*>(info.address);
while (cfg->ready.load(std::memory_order_acquire) != 1) { ::usleep(1000); }
// ... 读取并处理数据 ...
cfg->ready.store(2, std::memory_order_release);  // 通知发布方
```

注意：此模式不覆盖`shm_delete`场景。如果消费方修改了STL容器内容，发布方调用`shm_delete`时仍需使用模式一或模式二。

### 不应做的事

- 不要在信号"完成"后立即退出 — 对方进程需要时间完成`shm_delete`
- 不要在其他进程访问你的数据时调用`finalize()`或`reset()`
- 不要假设库会阻止跨节点映射失效 — 这是UBSE设备行为，库无法拦截

### 库提供的能力

- `publish()` / `lookup_by_type_blocking()` — 数据发现与同步
- `finalize()` — 显式清理并退出，修复ret=20/1005，替代依赖析构的隐式清理（见`uballoc_finalize`章节）
- 发布方进入cleanup后，消费方仍可发现其数据（bootstrap slot在`wait_for_unreferenced`期间保持`ready=1`）
- `wait_for_unreferenced()` 在所有 peer 心跳停止推进或硬超时后继续推进，不再永久挂起；正常退出场景下 shms 仍自动清理无残留
- 死 peer 检测：自动强制释放死亡 peer 的借用段（munmap + close fd + 标记 DETACHED）
- `check_remote_segments()` — 显式（非懒加载）attach远端段（线程安全，多线程并发调用不会重复attach）

### 库无法提供的能力

- 知道其他进程何时"完成访问"你的数据（需要应用层协调）
- 阻止进程退出时的跨节点映射失效（UBSE设备行为）
- 跨节点 borrower 崩溃后物理内存的自动回收——本地 `wait_for_unreferenced` 可在心跳检测后解阻塞并 unlink 名称，但物理内存需 UBSE daemon GC 或 `cleanup_shms_ub.sh` 脚本回收

### 清理残留共享内存

当进程崩溃或被kill后，其创建的共享内存对象可能残留。安装包附带两个清理脚本（位于`share/uballoc/scripts/`）：

**UBSE环境（`cleanup_shms_ub.sh`）：**

基于`ubsectl`自动发现并清理。脚本查询集群中所有匹配`ub-<heap_id>-*`前缀的shm，自动识别借方（borrower）和贷方（lender）节点，分两阶段清理（先detach再delete）。

```bash
# 清理默认heap_id="heap"的所有残留shm
./cleanup_shms_ub.sh

# 清理指定heap_id
UBALLOC_HEAP_ID=myheap ./cleanup_shms_ub.sh
```

要求：
- 本节点和所有对端节点的`PATH`中有`ubsectl`
- 到所有对端节点有免密SSH（或对端就是本节点）

**POSIX环境（`cleanup_shms.sh`）：**

基于`/dev/shm`文件路径清理。需要指定进程数和节点列表。

```bash
# 单机清理（2进程）
./cleanup_shms.sh 2

# 多节点：P0本地，P1在node1
./cleanup_shms.sh 2 "" node1

# 使用节点配置文件
./cleanup_shms.sh -f nodes.txt
```

`nodes.txt`格式（每行一个主机名，空行或"local"表示本机）：
```
local
10.0.0.2
10.0.0.3
```

可通过`UBALLOC_HEAP_ID`环境变量指定heap_id（默认为"heap"）。

**何时使用：**
- 进程崩溃后（`wait_for_unreferenced`挂起 → kill后残留shm）
- 测试间清理（确保干净环境）
- 定期维护（清理长期运行后积累的残留shm）

---

以上结果仅供参考，以实际运行结果为准。

---

## 内存归还相关常见问题

### SYNC模式和ASYNC模式有什么区别？

| | SYNC模式 | ASYNC模式（默认） |
|---|---|---|
| 触发方式 | malloc/free内联调`check_one_segment_for_reclaim` | 后台线程定时扫描`scan_all_segments` |
| 热路径开销 | 每次malloc/free做一次段扫描 | 仅在段变空时调`trigger_now()`（纳秒级） |
| 空闲期归还 | 不归还（无malloc/free事件则不触发） | 归还（后台线程自主扫描） |
| 后台线程 | 无 | 每进程一个（fork子进程自动跳过） |
| 适用场景 | 简单场景、持续高吞吐 | 生产环境、活动低谷期 |

### fork子进程会启动后台回收线程吗？

不会。fork子进程的`init()`检测到PID变化后跳过ReclaimThread创建。fork子进程通常短命（分配+释放后`_exit`），不需要后台回收。如果fork子进程需要回收，可通过SYNC模式或`purge()`触发。

---

## 节点定向分配

### 功能说明

`malloc_on` 在分配 API 上增加显式的放置目标：返回的内存物理上由指定节点背书（UBSE 的 provider/借出节点）。默认的 `malloc` 仍为本地节点优先，行为不变；节点定向是按次调用的可选能力。

```cpp
enum class NodeFallback : uint32_t { Fail = 0, Local = 1, AnyNode = 2 };

void*    malloc_on(size_t size, uint32_t node_index, NodeFallback fallback);
uint32_t node_index_local();              // 本进程所在节点
uint32_t node_index_of(const void* ptr);  // 某分配的物理背书节点
```

C API：`uballoc_malloc_on(size, node_index, uballoc_node_fallback_t)`、`uballoc_node_index_local()`、`uballoc_node_index_of(ptr)`。

### 语义

1. **供给顺序（Small/Large）**：优先复用本进程已持有的该节点内存（按段的背书节点过滤自有链表表头）；否则通过 UBSE 的 `provider` 节点集**在目标节点上**新供一个段。远端供段是关键能力：创建进程拥有该段（其 VA 区域、其段目录），而内存物理上位于目标节点。
2. **回退**：当目标节点无法满足请求——节点号无效、该节点无存活进程、增长失败（配额、`MAX_SEGMENTS`、节点宕机）、或在单节点 POSIX 构建上指定非零节点——`Fail` 返回 `nullptr`；`Local`/`AnyNode` 回退到普通 `malloc`。注意：节点定向增长的失败不会禁用后续增长（与普通增长失败不同）。
3. **保证**：结果的 `node_index_of(ptr)` 等于请求的节点。即使 `node_index == node_index_local()` 也成立——普通 `malloc` 在 `reuse-first` 亲和下可能返回跨节点内存，而 `malloc_on` 不会。
4. **Huge** 尺寸不支持节点定向，直接应用回退。
5. `free()` 不变（按所有权路由，与节点无关）。节点 N 背书的 slab 中的块后续也可能由普通 `malloc` 分出——无论哪个调用分出，内存都在节点 N 上。

### 缓存一致性规则

缓存行为是**基于位置**的：背书节点上的进程通过自身缓存访问该内存（self-map）；其他所有进程——包括在远端节点上创建段的创建者本身——通过跨 fabric 的非缓存（NC）方式访问。为**在节点 N 上被访问**的数据使用 `malloc_on(N)`。

### v1 限制

- 不复用*其他* rank 持有的该节点空闲容量（每次 `malloc_on` 增长新供一个段；空闲段经既有 decay 路径归还）。
- 仅过滤自有链表表头（不做深扫描）。
- `node_index_of` 对 Huge 分配、非 uballoc 指针、以及所属 rank 元数据未在本地映射的段返回 `(uint32_t)-1`。

### 测试

`tests/unit/test_malloc_on.cpp` —— POSIX 自动化子集 + 双节点 UBSE 手工用例（`UBALLOC_ROLE=P0|P1`）。

---

## 交错分配

### 功能说明

`malloc_interleaved` 分配一段连续的虚拟内存，其物理背书逐块轮换：前 `piece_size` 字节由列表中的第一个节点背书，接下来一块由第二个节点背书，依此循环。所有进程把同一次分配的各个块映射到相同的地址。

```cpp
void* malloc_interleaved(size_t size, uint32_t type_id,
                         const uint32_t* nodes, size_t node_count,
                         size_t piece_size = 0);
void* map_interleaved(uint32_t type_id);     // 在本进程映射该区间
void* map_interleaved(const void* ptr);
bool  free_interleaved(void* ptr);
```

C API：`uballoc_malloc_interleaved(size, type_id, nodes, node_count, piece_size)`、`uballoc_map_interleaved(type_id)`、`uballoc_free_interleaved(ptr)`。

### 规则

- `nodes` 为逻辑节点索引，含义同 `malloc_on`；`(uint32_t)-1` 表示调用进程所在节点。调用时列表中的每个节点都必须有存活进程，否则返回 `NULL`。
- 区间大小是 `node_count × piece_size` 的整数倍且不小于 `size`。`piece_size` 为 0 时取 4 MiB；其他取值须能整除 128 MiB，即从一页到 128 MiB 的 2 的幂。
- 每个使用该区间的进程需要为每个分块建立一个映射。80 GB 在 4 MiB 分块时需要 20,480 个映射，2 MiB 分块时需要 40,960 个；1 MiB 分块需要 81,920 个，超过这些节点上进程默认允许的 65,530 个。
- 每个节点以一个共享内存对象提供 `区间大小 / node_count` 字节；区间由这些对象的分块映射拼成（`interleave.hpp`）。
- `type_id` 非 0 时，区间按 `malloc(size, type_id)` 的方式发布。其他进程调用 `map_interleaved(type_id)` 得到相同的地址。与 `malloc(size, type_id)` 一样，区间在调用方初始化之前即已发布。
- `free_interleaved` 取消发布、从调用进程移除各分块并删除对象。应在其他进程都停止使用该区间之后调用；仍被其他进程使用的对象在清理 heap 时删除。
- 交错区共 256 GB，同时最多 1,024 次分配。heap 存续期间，已释放的区间不会被复用。

### 本版本的局限

- 仅在 load/store 模式下验证；可缓存模式未测试。
- 每个使用该区间的进程都要映射全部分块：80 GB、4 MiB 分块共 20,480 个映射，在 node3 上约需 0.1 s。
- 节点故障时，由该节点背书的分块随之丢失，没有恢复机制。

### 测试

`example/interleave_example.cpp` 用两个进程演示该接口：第二个进程在两个节点上分配一段区间，第一个进程映射它并与之交换数据。`tests/unit/test_interleave.cpp` 在单节点运行。`tests/unit/test_interleave_2node.cpp` 由 `scripts/run_examples.sh` 在两个节点上运行（`interleave_two_node`）。
---

## 缓存一致性

### 概述

跨节点共享内存段在创建时显式选择一致性契约——**CC**（可缓存）或 **NC**（强一致，`O_SYNC`）。契约为 heap 级（同一 heap 的所有段使用同一契约），并按段记录在 `SegmentDescriptor.coherence_flags` 中，使借用方始终匹配出借方的实际 backing。

### 默认：由 `ub_feature` 探测

`init()` 时 uballoc 读取 `/sys/bus/ub/ub_feature`，检查 bit 3（`Share(CC)+`）：

- **`Share(CC)+`** → 默认 CC。在 Sharing(CC)+ fabric 上 NC（`O_SYNC`）打开会被设备驱动拒绝，因此 CC 是唯一可用契约，**应用无需设置任何环境变量**。
- **`Share(CC)−`** → 默认 NC（仅 NC 可用；CC 创建由 provider 优雅降级为 NC）。

### 覆盖：`UBALLOC_COHERENCE`

| 取值 | 效果 |
|------|------|
| `cc` | 强制 CC（跳过探测；可用于测试） |
| `nc` | 强制 NC（覆盖 `Share(CC)+` 探测——注意：在 Sharing(CC)+ fabric 上 NC 打开会失败） |
| 未设置 | 使用探测默认值 |

### CC 模式：应用手动 cache 维护

CC 段跨节点**非强一致**。写方与读方必须执行显式 cache 维护（AR-25）：

- **写方**：`写数据 → 发布/释放（store 标志）→ uballoc_cache_writeback(ptr, len)`
- **读方**：`获取（lookup）→ uballoc_cache_invalidate(ptr, len) → 读`

writeback 必须在 release store 之后执行，确保新写入的发布标志随 payload 一起刷到 Point of Coherency。

API 受安全门保护：对 NC 段的调用会被拒绝（返回 false）——NC 已强一致，显式维护既无必要也不安全。POSIX 上为 no-op（CC 标志在 POSIX 上是 no-op）。

```c
#include <uballoc.h>

// 写方（P0）
fill(buf, size, pattern);
publish(buf, size, type_id);           // 发布指针（release store）
uballoc_cache_writeback(buf, size);    // dc cvac + dsb sy（aarch64）—— store 之后刷

// 读方（P1）
auto info = lookup_by_type_blocking(type_id, timeout_ms);
uballoc_cache_invalidate(info.address, info.size);  // dc civac + dsb sy
verify(info.address, info.size, pattern);
```

粒度为 64 字节 cache line。共享缓冲区结构应将对端会修改的字段（如自旋锁）与只读 payload 字段分到不同 cache line，避免 false-sharing 写回覆盖对端的写。

### 测试

- `tests/unit/test_ar24_coherence.cpp` —— CC 段创建 + 描述符一致性属性（含 fabric-gated 跨节点用例 AR24-4/AR24-5）。
- `tests/unit/test_ar25_cache_maintenance.cpp` —— 公开 API + 安全门（AR25-1~4 POSIX）。

---

## 发布注册表（Published Registry）

### 概述

发布注册表维护 `type_id` → `(地址, 大小, 属主进程)` 的映射，用于跨进程发现。支持最多 `UBALLOC_MAX_TYPE_ID`（默认 1,000,000；客户要求的 10,000,000 已在真实集群上验证）个并发已发布条目。

注册表是所有进程共享的直接索引数组，由 P0 创建、各进程映射。每条目 16 字节，即容量 × 16 字节的共享内存。由于 UBSE 守护进程拒绝创建超过约 160 MB 的 shm，大容量注册表会自动按最大 128 MiB 分块（`ub-{heap_id}-registry`、`ub-{heap_id}-registry-1`、…）并连续映射——API 与 O(1) 索引运算不受影响。发布采用三步原子协议（认领 → 写大小 → 激活）；查找为 O(1)——一次原子读。

### API

```cpp
// O(1) —— 推荐的取消发布方式（热路径首选）
bool uballoc::unpublish_by_type(uint32_t type_id);

// O(n) —— 向后兼容的按地址取消发布（全表扫描）
bool uballoc::unpublish(void* ptr);
bool uballoc::unpublish(void* ptr, int owner_process);

// O(n) —— 冷路径（全表扫描）
uballoc::PublishedInfo uballoc::lookup_by_address(void* ptr);
```

C API：`uballoc_unpublish_by_type(type_id)`。

### 语义

- **容量**：通过 `UBALLOC_MAX_TYPE_ID` 配置（默认 1M；上限 268,435,456，受 4 GB 注册表 VA 预留约束）。P0 的值具有权威性；后加入进程沿用之（不一致时告警）。已在真实 UBSE 集群上验证 100k / 262144 / 1M / 10M。
- **槽位可回收**：`unpublish` 立即释放槽位供同 type_id 复用（移除了旧版 256 条目"粘性槽位"行为）。
- **`unpublish(void*)` 为 O(n)**：热路径请使用 O(1) 的 `unpublish_by_type(type_id)`。
- **`lookup_by_address` 为 O(n)**：全表扫描。发现场景请使用 O(1) 的 `lookup_by_type`。
- **内部指针**：`publish(ptr, size, type_id)` 接受任意指针与任意大小——大小按传入值原样存储，不从分配器元数据推导。支持大分配的子区域发布。
- **崩溃清理**：当发布因 type_id 被已死亡 peer 占用而失败时（同节点 `kill` 检查），槽位被惰性回收后重试发布。

### 相对 V1（256 条目注册表）的破坏性变更

| V1（旧） | V2（新） |
|---|---|
| 最多 256 个 type_id | `UBALLOC_MAX_TYPE_ID`（默认 1M） |
| 元数据 shm 内的每进程注册表 | 专用 shm 中的单一共享注册表（超过 128 MiB 自动分块） |
| 粘性槽位（unpublish 不释放） | unpublish 即回收槽位 |
| `unpublish(void*)` 为 O(256) | `unpublish(void*)` 为 O(n)——请改用 `unpublish_by_type` |
| `lookup_by_address` 为 O(P×256) | `lookup_by_address` 为 O(n) |

---

## 死节点心跳检测

### 功能说明

当远端进程崩溃而未正常释放共享内存借用时，本地进程的 `wait_for_unreferenced()` 会永久挂起。死节点心跳检测机制将此"永久挂起"转化为"有限时间内自动解阻塞"。

每进程周期性递增 bootstrap 槽位中的心跳计数器。其他进程通过观察该计数器是否停止推进来判断 peer 是否存活——若计数器在 `UBALLOC_DEAD_PEER_TIMEOUT_MS` 时间内未递增，则判定该 peer 已死亡，自动强制释放其借用段，`wait_for_unreferenced` 也不再永久挂起。

> **注意**：心跳使用计数器而非时间戳，因为不同节点的 `CLOCK_MONOTONIC` 时钟基准不同，跨节点比较时间戳会导致误判。计数器方案中，reader 用自己的本地时钟测量"计数器多久没变了"，不跨节点比较时间。

> **残留场景**：`wait_for_unreferenced` 的心跳解阻塞仅在所有 peer 均死亡/静默时生效。若集群中存在另一个常驻存活进程（心跳正常），即使残留引用实际来自已崩溃的跨节点 borrower，`wait_for_unreferenced` 仍会因该存活进程而继续等待。此场景下需配置 `UBALLOC_WAIT_UNREFERENCED_TIMEOUT_MS` 设硬超时兜底，或依赖 UBSE daemon 的 import lease 过期机制回收。

> **进程暂停风险**：进程被 `SIGSTOP` 暂停（如调试器 attach、`Ctrl+Z`）时心跳线程也暂停，可能被误判死亡，导致其借用段被强制回收。生产环境应避免对 uballoc 进程使用 `SIGSTOP`。

---

## 已知问题：UBSE VMA 销毁

**严重程度：高** — 影响 UBSE 后端的多进程/多线程场景。

### 问题描述

UBSE 设备驱动或运行时在执行跨进程 `shm_create`/`shm_attach` 操作时，会**销毁**目标进程地址空间中已有的 mmap'd VMA（虚拟内存区域）。VMA 被完全销毁（不是 PROT_NONE，而是从 `/proc/PID/maps` 中消失），导致后续访问该地址时触发 SIGSEGV。

### 影响

- **uffd 无法捕获此故障**：uffd 只能捕获 uffd 注册 VMA 上的"缺页"故障。VMA 被销毁后，没有 uffd 注册，故障变为原始 SIGSEGV。
- **不加处理则进程崩溃**：SIGSEGV 默认行为是终止进程。
- **多线程 STL 容器场景易触发**：`test_multi_thread`（4 生产线程 + 4 消费线程，STL 容器 clear+refill）中观察到此问题。单线程测试（如 `test_stl`）因时序不同通常不触发。

### 当前方案：SIGSEGV+SIGBUS handler 作为安全网

在 uffd 激活时**也安装** SIGSEGV+SIGBUS handler（在 `uballoc_uffd_auto_init` 构造函数和 `try_enable_uffd_locked` 中）。handler 检测到 VA 范围内的故障时，从 `g_fh_entries` 注册表中查找对应的段 fd，重新 `mmap(MAP_FIXED, PROT_RW)` 恢复映射，故障线程继续执行。

**stderr 诊断输出：**
- `fh_sigsegv: resolved remap fault=0x...` — handler 重新映射了被销毁的 VMA（正常运行，无需担心）
- `fh_sigsegv: fault=0x... reason=...` + maps dump — handler 无法恢复，进程即将崩溃

### 根因

UBSE 设备驱动行为，超出 uballoc 控制范围。需要 UBSE 团队调查：
- `ubs_mem_shm_attach`/`ubs_mem_shm_create` 是否会修改调用进程的已有 VMA？
- UBSE 内核模块是否会在其他进程创建 shm 时 munmap 其地址空间中的 VMA？

### 规避建议

- 每次测试前运行 `cleanup_shms_ub.sh` 清理残留 shm
- 多线程场景中，生产端先启动、消费端后启动可减少触发概率
- 关注 stderr 中的 `fh_sigsegv: resolved` 消息——如果频繁出现，说明 VMA 销毁正在发生

---

Licensed under the Apache License, Version 2.0.
See [LICENSE](LICENSE) for the full license text.
