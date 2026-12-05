# mini-kv-server 性能基准与底层深挖报告

本文档记录 `mini-kv-server` 各核心模块与端到端服务的定量压测数据及底层原理实验。所有实验均遵循「问题 -> 假设 -> 实验方法 -> 数据 -> 结论 -> 对设计的影响」的统一结构，并给出可复现命令。

---

## 测试环境与构建配置

| 项目 | 参数 |
| :--- | :--- |
| CPU | AMD Ryzen 7 H 255（x86_64，Little Endian，4 vCPU，~3.79 GHz，单核 Cache 1024 KB） |
| 虚拟化环境 | KVM 全虚拟化（Linux 虚拟机） |
| 操作系统与内核 | Ubuntu Linux，内核 `7.0.0-44-generic` |
| 编译器 | `g++ (Ubuntu 15.2.0-16ubuntu1) 15.2.0` |
| 构建配置 | CMake `release` preset（`-O2`/`-O3`，关闭 ASan / TSan） |
| 隔离与采样说明 | 单线程微基准通过 `taskset -c 0` 绑核运行；内存 `VmRSS` 实验按独立进程运行以避免 glibc `ptmalloc2` 缓存块干扰 |

---

## 深挖实验总览表

| 阶段 | 实验主题 | 核心实测数据 | 关键结论与对设计的影响 |
| :--- | :--- | :--- | :--- |
| Day 8 | 异构查找堆分配 | 10 万次 40B 键查询：`std::string` 键 100,000 次 `malloc` vs `string_view` 键 **0 次** | 在 C++17 下用 `unordered_map<string_view, ListIter>` 消除读路径临时堆分配 |
| Day 8 | 单条目真实内存开销 | `15B+15B (SSO)`：168.71 B（5.62x）；`16B+16B (Heap)`：**232.71 B（7.27x）**，差值精确 **64.00 B** | 量化节点级 `malloc` 与 SSO 跨越代价，作为 V2 对象池 + 侵入式链表的数据依据 |
| Day 8 | `rehash` 尾延迟 | 100 万次 `set`：P99.9 `153.04 us -> 6.57 us`（降 23.3x），Max `157.43 ms -> 0.91 ms`（降 173x） | 构造期 `cache_.reserve(capacity)` 彻底消除百毫秒级 `rehash` 阻塞尖刺 |
| Day 8 | `steady_clock::now()` 开销 | `steady_clock::now()` 32.56 ns vs `get()` 654.78 ns（占比 **4.97%**） | vDSO 用户态时钟占比极低，V1 无需引入定时缓存时钟；优化重心应放在内存局部性 |
| Day 10 | 分片锁扩展与伪共享 | 待补（1 vs 32 分片、普通排列 vs `alignas(64)`、`context-switches`） | — |
| Day 11 | `write()` vs `fsync()` 与 AOF 对比 | 待补（`always` vs `everysec` 吞吐与 P99） | — |
| Day 19 | `redis-benchmark` 梯度与 Pipeline | 待补（1/16/64/256 并发 × `-P 1`/`-P 16` × 1/2/4 线程） | — |
| Day 20 | `perf stat` 与 CPU 火焰图 | 待补（IPC、Cache Miss 率、热点占比归因） | — |

---

## 模块级微基准与底层深挖

### 存储引擎单线程特性与底层开销（`LRUCache`）

复现命令：

```bash
cmake --preset release && cmake --build --preset release --target lru_deep_dive_bench -j$(nproc)
taskset -c 0 ./build/release/lru_deep_dive_bench core
taskset -c 0 ./build/release/lru_deep_dive_bench mem15
taskset -c 0 ./build/release/lru_deep_dive_bench mem16
taskset -c 0 ./build/release/lru_deep_dive_bench rehash
python3 bench/plot_day8.py
```

#### 异构查找堆分配对比

- **问题**：C++17 的 `std::unordered_map<std::string, ...>` 不支持透明哈希，使用 `std::string_view` 查询长键时会触发临时 `std::string` 堆分配，如何消除该热路径开销？
- **假设**：将 `std::list<Node>` 作为 `std::string key` 的唯一所有者，哈希表改用 `std::unordered_map<std::string_view, ListIter>` 指向 `Node::key`，可将查询路径对键的堆分配降至 0。
- **实验方法**：重载全局 `operator new` 统计堆分配次数，以 40 字节长键（超过 15B SSO 阈值）连续执行 100,000 次命中查询（短 value `"v"` 避开返回值堆分配干扰）。
- **实测数据**：
  - 传统 `std::unordered_map<std::string, int>`（`find(std::string(sv))`）：**100,000 次**堆分配；
  - 本项目 `LRUCache::get(sv)`：**0 次**堆分配。
- **结论与对设计的影响**：采用 `std::unordered_map<std::string_view, ListIter>` 并严格遵守 4 条生命周期顺序红线（先删 map 再删 list、绑定 `it->key`、复用先 `extract` 再改 `it->key` 再重绑、`cache_list_` 声明在 `cache_` 之前且禁拷贝），在 C++17 下零代价实现异构查找，同时省去一份 `std::string key` 的重复存储。

#### 单条目真实内存开销与 SSO 阈值实证

- **问题**：`std::list<Node>` + `std::unordered_map` 组合下，每个 KV 条目的真实物理内存占用与放大倍数是多少？
- **假设**：节点级独立 `malloc` 与指针开销将导致单条目占用 ~230–250 B（相对 32B 有效载荷放大 7–8 倍），且 15B 与 16B 跨过 GCC `libstdc++` SSO 阈值时会产生显著跃升。
- **实验方法**：分两个独立进程分别向 `LRUCache(1'000'000)` 插入 100 万条 `15B+15B` 与 `16B+16B` 记录，读取 `/proc/self/status` 的 `VmRSS` 增量。
- **实测数据**：

| 载荷规格 | 有效载荷 | `VmRSS` 增量（100 万条） | 单条目真实占用 | 内存放大倍数 |
| :--- | :---: | :---: | :---: | :---: |
| `15B key + 15B value`（SSO） | 30 B | 160.89 MB | **168.71 B** | 5.62x |
| `16B key + 16B value`（Heap） | 32 B | 221.93 MB | **232.71 B** | 7.27x |

- **结论与对设计的影响**：载荷仅多 2 字节（key/value 各多 1 字节）突破 15B SSO 上限后，单条目占用精确暴涨 **`64.00 B`**（2 次 `malloc(17)` 对应 64 位 glibc `ptmalloc2` 最小 chunk `32B × 2`）。7.27 倍的内存放大主要由 `std::list` 节点、`unordered_map` 节点与字符串堆块的多重 `malloc` 及元数据引起，这是 V2 演进为「连续对象池 + 侵入式双向链表」的核心量化依据。

#### `rehash` 尾延迟分布对比

- **问题**：`unordered_map` 在容量增长过程中触发全表 `rehash` 会造成多大的写路径尾延迟尖刺？构造期 `reserve(capacity)` 改善幅度如何？
- **假设**：不预留桶数组时，扩容 `rehash` 将产生毫秒乃至百毫秒级 Max 延迟尖刺；预留桶数组后尾延迟大幅收敛。
- **实验方法**：预先构造 100 万条 `16B+16B` 键值，逐次以 `steady_clock::now()` 记录无 `reserve` 对照组与有 `reserve(capacity)` 实验组的单次 `set()` 纳秒耗时，统计全分位数及每 1000 次操作的窗口最大延迟。
- **实测数据**：

| 分位数 | 无 `reserve()` | 有 `reserve(capacity)` | 改善幅度 |
| :--- | :---: | :---: | :---: |
| P50 | 471 ns | **300 ns** | 降低 36% |
| P90 | 1,323 ns | **871 ns** | 降低 34% |
| P99 | 12.98 us | **1.52 us** | 降低 8.5x |
| P99.9 | 153.04 us | **6.57 us** | 降低 23.3x |
| P99.99 | 288.11 us | **216.10 us** | 降低 25% |
| Max | **157.43 ms** | **0.91 ms** | 降低 **173x** |

![1M set Rehash Spikes](bench/results/rehash_spikes.png)

![1M set Latency Percentiles](bench/results/rehash_percentiles.png)

- **结论与对设计的影响**：无 `reserve` 时 `rehash` 引发高达 157.43 ms 的阻塞尖刺；在 `LRUCache` 构造函数中强制执行 `cache_.reserve(capacity)` 后，P99.9 降至 6.57 us，Max 尖刺削平 173 倍。

#### `steady_clock::now()` vDSO 时钟开销占比

- **问题**：每次 `get()` 均调用 `std::chrono::steady_clock::now()` 做惰性过期校验，是否会成为热路径性能瓶颈？
- **假设**：Linux x86-64 下 `steady_clock::now()` 走 vDSO 用户态读取 TSC，不陷入内核，占比应低于 10%。
- **实验方法**：连续调用 1000 万次 `steady_clock::now()` 计算单次均值；在 10 万条带 TTL 的 `LRUCache` 上执行 100 万次随机命中 `get()` 计算单次均值。
- **实测数据**：
  - `steady_clock::now()` 平均耗时：**32.56 ns**；
  - `LRUCache::get()` 平均耗时：**654.78 ns**；
  - 时钟调用占比：**4.97%**。

![Memory Overhead and Clock Cost](bench/results/memory_and_clock.png)

- **结论与对设计的影响**：时钟调用仅占 `get()` 耗时的不到 5%，V1 无需引入定时缓存时间戳增加实现复杂度与过期精度误差；同时 654.78 ns 的 `get()` 耗时反映出 10 万条目超出 L2 Cache 后，四级指针跳转（桶数组 -> 哈希节点 -> `list` 节点 -> 字符串堆内存）导致的 Cache Miss 才是核心瓶颈。

---

### 并发扩展与分片锁微基准（`ShardedLRUCache`，Day 10 待补）

- 1 分片全局锁 vs 32 分片锁（1 / 2 / 4 / 8 线程随机读写 QPS 曲线）
- 伪共享对比：普通分片数组 vs `alignas(64)` 对齐（8 线程 QPS 与 `perf stat -e cache-misses`）
- 锁竞争代价：1 分片 vs 32 分片上下文切换次数（`perf stat -e context-switches`）

---

### 异步双缓冲 AOF 持久化对比（`AsyncAofLogger`，Day 11 待补）

- 单次 4KB `write()` vs `fsync()` 延迟对比
- 同步 `FsyncPolicy::kAlways` vs 异步双缓冲 `FsyncPolicy::kEverySec` 写吞吐与 P99 延迟

---

## 端到端压测报告（`redis-benchmark`，Day 19 待补）

- 梯度矩阵：`1 / 16 / 64 / 256` 并发连接 × `-P 1` / `-P 16` × `--threads 1 / 2 / 4`
- Pipeline 系统调用摊薄统计（`strace -c -f`）

---

## 硬件性能剖析与瓶颈归因（`perf stat` 与火焰图，Day 20 待补）

- `perf stat -e cycles,instructions,cache-references,cache-misses,context-switches` 指标表
- CPU 火焰图热点拆解与 V2 优化路线图