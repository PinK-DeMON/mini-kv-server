# mini-kv-server

[![CI (ASan & TSan)](https://github.com/PinK-DeMON/mini-kv-server/actions/workflows/ci.yml/badge.svg)](https://github.com/PinK-DeMON/mini-kv-server/actions/workflows/ci.yml)

基于 Modern C++17 与 Linux 系统编程实现的高并发内存 KV 缓存服务，目标兼容 Redis RESP2 协议子集（可直接对接 `redis-cli` 与 `redis-benchmark`），支持 $O(1)$ LRU 淘汰、TTL 过期管理、32 分片细粒度并发控制与独立后台双缓冲异步 AOF 持久化。

---

## 目标架构

```mermaid
flowchart LR
    C["Clients<br/>(redis-cli / redis-benchmark)"] --> N

    subgraph Network["网络层（SO_REUSEPORT Multi-Reactor）"]
        N["N × EventLoop (epoll)<br/>Connection 缓冲 + 增量 RESP2 解析"]
    end

    N --> D["CommandDispatcher<br/>(SET / GET / DEL / EXPIRE / TTL / PING)"]
    D -->|"with_lock(key, fn)"| S

    subgraph Storage["存储引擎（ShardedLRUCache）"]
        S["32 × alignas(64) Shard<br/>独立 std::mutex + O(1) LRUCache"]
    end

    S -.->|"锁内纯内存 append()"| A

    subgraph Persist["持久化引擎（AsyncAofLogger）"]
        A["双缓冲切换（current / next）<br/>独立后台线程批量 write() + 按策略 fsync()"] --> Disk["AOF 文件（截断尾部容错）"]
    end
```

---

## 核心特性与当前进度

- **基础资源与并发组件**
  - [x] `FdGuard`：POSIX 文件描述符 RAII 独占封装（零泄漏、支持 move）
  - [x] `BlockingQueue<T>`：支持 move-only 类型的有界线程安全阻塞队列与优雅停机
- **高并发存储引擎**
  - [x] `LRUCache`：`std::list` + `std::unordered_map<std::string_view, ListIter>` 实现零冗余键存储与 C++17 异构查找；双时钟 TTL（运行期 `steady_clock` + 持久化绝对 Unix 毫秒）；惰性删除 + 反向采样清理
  - [x] `ShardedLRUCache`：64 字节缓存行对齐的 32 分片锁（2 的幂位运算路由、原子轮询采样清理），暴露 `with_lock(key, fn)` 锁内钩子以保证内存修改与 AOF 追加顺序一致
- **异步持久化引擎**
  - [x] `AsyncAofLogger`：独立后台刷盘线程 + Muduo 风格双缓冲零拷贝交换，支持 `FsyncPolicy::kAlways / kEverySec / kNo` 三种刷盘策略，以及重启回放时的末尾残缺帧 `ftruncate` 截断容错
- **工程质量与 CI**
  - [x] `CMakePresets.json` 独立构建矩阵（`debug-asan` / `debug-tsan` / `release`）
  - [x] GoogleTest 单元测试覆盖核心边界与高并发竞争，接入 GitHub Actions CI
- **网络层与全链路集成（进行中）**
  - [ ] Linux `epoll` 多客户端并发网络层与 `EventLoop` / `Connection` 封装
  - [ ] 增量式二进制安全 RESP2 解析器与 `CommandDispatcher`
  - [ ] `SO_REUSEPORT` 多 Reactor 合体、`redis-benchmark` 端到端压测与性能剖析

---

## 模块级微基准摘要

完整实验方法、硬件环境（AMD Ryzen 7 H 255 / 4 vCPU KVM / Ubuntu Linux / `g++ 15.2.0` / `release` preset）与对比图表详见 [BENCHMARK.md](BENCHMARK.md)。

| 模块 | 实验主题 | 核心实测对比 | 结论与设计落地 |
| :--- | :--- | :--- | :--- |
| `LRUCache` | C++17 异构查找 | 10 万次 40B 长键查询：`std::string` 键 100,000 次 `malloc` vs `string_view` 键 **0 次** | `list` 独占键所有权，哈希表存 `string_view` 消除读路径堆分配 |
| `LRUCache` | `rehash` 尾延迟 | 100 万次 `set`：P99.9 `153.04 us -> 6.57 us`（**降 23.3x**），Max `157.43 ms -> 0.91 ms`（**降 173x**） | 构造期 `cache_.reserve(capacity)` 消除百毫秒级阻塞尖刺 |
| `ShardedLRUCache` | 1 分片 vs 32 分片 | 8 线程（80% `get` / 20% `set`）：0.67M vs **2.78M QPS（4.15x）**；自愿上下文切换 **-92.6%** | 放弃全局锁与读写锁，采用 32 分片 + `alignas(64)` 防伪共享 |
| `AsyncAofLogger` | 同步 vs 异步双缓冲 AOF | 真实磁盘（ext4）：`kAlways` 202 ops/s（P99 `7.65 ms`）vs `kEverySec` **7.52M ops/s（P99 `0.08 us`，37,210x）** | 后台线程批量 `write()` + 按秒节流 `fsync()`，默认阈值 64 KB |

---

## 构建与测试

依赖要求：Linux、CMake >= 3.20、支持 C++17 的 GCC / Clang、Ninja（或 Make）。GoogleTest 通过 CMake `FetchContent` 自动拉取。

### 运行 ASan / UBSan 测试（内存泄漏与越界检测）

```bash
cmake --preset debug-asan
cmake --build --preset debug-asan -j$(nproc)
ctest --preset debug-asan --output-on-failure
```

### 运行 TSan 测试（多线程数据竞争与死锁检测）

```bash
cmake --preset debug-tsan
cmake --build --preset debug-tsan -j$(nproc)
ctest --preset debug-tsan --output-on-failure
```

### 运行 Release 基准测试

```bash
cmake --preset release
cmake --build --preset release -j$(nproc)
./build/release/sharded_lru_bench --mode scaling
./build/release/async_aof_logger_bench
```

---

## 仓库目录结构

```text
mini-kv-server/
├── .github/workflows/ci.yml        # GitHub Actions CI（ASan + TSan）
├── include/                        # 核心头文件
├── tests/                          # GoogleTest 单元与并发边界测试
├── bench                           # 模块级微基准测试与 Python 绘图脚本
│   ├── async_aof_logger_bench
│   ├── lru_bench
│   ├── results                     # 基准汇总 CSV 与生成的 PNG 图表
│   │   ├── async_aof_logger_bench
│   │   ├── lru_bench
│   │   └── sharded_lru_cache_bench
│   └── sharded_lru_cache_bench
├── DEMO_parse_set_command
├── examples                        # 网络编程阶段示例（Echo Server 等）
├── CMakeLists.txt
├── CMakePresets.json
├── BENCHMARK.md                    # 性能基准与底层原理探究报告
└── README.md
```

---

## 架构设计笔记（持续更新）

- **为什么 LRU 不能用 `std::shared_mutex` 读写锁**：`get()` 命中后必须调整双向链表顺序（`splice`）并在过期时惰性删除，本质仍是写操作，读写锁会退化为独占互斥锁。
- **为什么采用 `SO_REUSEPORT` 多 Reactor 而非单 Reactor + 线程池**：*(待 Day 12 补充)*