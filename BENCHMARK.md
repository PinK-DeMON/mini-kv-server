# mini-kv-server 性能基准与底层原理报告

本文档记录 `mini-kv-server` 各核心模块与端到端服务的定量压测数据及底层原理实验。

---

## 测试环境与构建配置

| 项目 | 参数 |
| :--- | :--- |
| CPU | AMD Ryzen 7 H 255（x86_64，Little Endian，4 vCPU，~3.79 GHz，单核 L2 Cache 1024 KB） |
| 虚拟化环境 | KVM 全虚拟化（Linux 虚拟机） |
| 操作系统与内核 | Ubuntu Linux，内核 `7.0.0-44-generic` |
| 编译器 | `g++ (Ubuntu 15.2.0-16ubuntu1) 15.2.0` |
| 构建配置 | CMake `release` preset（`-O2`，关闭 ASan / TSan） |
| 隔离与采样说明 | 单线程微基准通过 `taskset -c 0` 绑核运行；内存 `VmRSS` 实验按独立进程运行，避免 glibc `ptmalloc2` 缓存块干扰 |
| 性能观测工具 | 已设 `kernel.perf_event_paranoid=-1`；KVM 未透传硬件 PMU，`cache-references`/`cache-misses` 为 `<not supported>`；内核软件事件 `context-switches`、`cpu-migrations`、`/usr/bin/time -v` 及 `strace -c` 可用 |
| 持久化存储说明 | AOF 磁盘实验运行于真实磁盘文件系统（`build/` 目录），规避 `/tmp` 挂载 `tmpfs` 内存盘导致 `fsync()` 走 `noop_fsync`（实测仅 `0.33 us`）的失真；底层仍为 KVM 虚拟磁盘，延迟受宿主机刷盘策略影响 |

---

## 实验总览

| 编号 | 实验主题 | 核心实测数据 | 关键结论与对设计的影响 |
| :--- | :--- | :--- | :--- |
| 1.1 | 异构查找堆分配 | 10 万次 40B 键查询：`std::string` 键 100,000 次 `malloc` vs `string_view` 键 **0 次** | C++17 下用 `unordered_map<string_view, ListIter>` 消除读路径临时堆分配 |
| 1.2 | 单条目真实内存开销 | `15B+15B (SSO)`：168.71 B（5.62x）；`16B+16B (Heap)`：**232.71 B（7.27x）**，差值精确 **64.00 B** | 量化节点级 `malloc` 与 SSO 跨越代价，作为 V2 对象池 + 侵入式链表的数据依据 |
| 1.3 | `rehash` 尾延迟 | 100 万次 `set`：P99.9 `153.04 us -> 6.57 us`（降 23.3x），Max `157.43 ms -> 0.91 ms`（降 173x） | 构造期 `cache_.reserve(capacity)` 消除百毫秒级 `rehash` 阻塞尖刺 |
| 1.4 | `steady_clock::now()` 开销 | `steady_clock::now()` 32.56 ns vs `get()` 654.78 ns（占比 **4.97%**） | vDSO 时钟占比低，V1 无需定时缓存时钟；优化重心应放在内存局部性 |
| 2.1 | 分片锁多线程扩展 | 8 线程（80% `get` / 20% `set`）：1 分片 0.67M vs 32 分片 **2.78M QPS（4.15x）** | 放弃全局锁与读写锁，V1 采用 32 分片局部近似 LRU 换取多核吞吐 |
| 2.2 | 伪共享与 64B 对齐 | 纯净锁计数（4T）：无对齐 130.4M vs `alignas(64)` **298.6M ops/s（2.29x）**；真实分片 `sizeof` 同为 128 B | `Shard` 保留 `alignas(64)`（当前零内存增量），防御后续新增可写字段引发伪共享 |
| 2.3 | 锁竞争与 `futex` 切换 | 8 线程 400 万 ops：自愿切换 `901.6k -> 66.7k`（**-92.6%**），内核态耗时 `7.36 s -> 1.49 s`（**-4.94x**） | 验证全局锁 `futex` 陷入内核的代价；约束 `with_lock` 临界区仅执行纯内存操作 |
| 2.4 | 工作集与 Cache 局部性 | 32 分片 8 线程纯 `get`：L2 16.06M -> L3 4.65M（-3.45x）-> RAM **1.81M QPS（-8.86x）** | 量化离散堆节点指针跳转的内存墙瓶颈，确立 V2 连续内存布局演进方向 |
| 3.1 | 同步 vs 异步双缓冲 AOF | `kAlways` 202 ops/s（P99 `7.65 ms`）vs `kEverySec` **7.52M ops/s（P99 `0.08 us`）** | 双缓冲将毫秒级磁盘刷盘剥离出前台热路径，吞吐提升 **3.72 万倍** |
| 3.2 | `write()` vs `fsync()` 本质开销 | 4 KB `write()` 均值 `10.45 us`（P50 `7.86 us`）vs `fsync()` 均值 **`5.52 ms`（528x）** | 量化 Page Cache 写入与物理落盘的近 3 个数量级鸿沟，明确 `kill -9` 与断电丢失边界 |
| 3.3 | AOF 批量阈值曲线 | 阈值 `4 KB -> 64 KB -> 1 MB`：P99 `0.61 us -> 0.08 us -> 0.10 us`，P99.9 `6.73 -> 1.64 us` | 选定 **64 KB** 为默认交换阈值，兼顾低尾延迟、系统调用摊薄与崩溃丢失上限 |
| 4.1 | `epoll` LT vs ET 系统调用次数 | `10 × 64 KB`：`epoll_wait` 从 `164` 降至 **`9`（-94.5% / 18.2x）**，总调用 `501 -> 353`（-29.5%） | 量化 ET 循环抽干对 `epoll_wait` 唤醒次数的摊薄效果及额外 `EAGAIN` 探底代价 |
| 4.2 | `epoll` LT vs ET 吞吐与延迟 | `1c 64B` LT 占优（9.39k vs 3.32k）；`16c 64KB` ET 达 **`1.94x` 吞吐**、P99 降 **`59.9%`** | 确立网络层采用 **LT + 64 KB `readv` 栈上临时缓冲**，兼得小包零多余 `EAGAIN` 与大包单次吞完 |
| 5.1 | 单请求全链路堆分配剖析（`operator new`） | `PING`/`GET miss`/`GET SSO` 均 **0 次**；修复 `ShardedLRUCache::set` 漏 `std::move` 后 `SET new (32B)` 由 `6 次 (268 B)` 降至 **`4 次 (202 B)`**，`SET upd` 由 `4 次 (132 B)` 降至 **`2 次 (66 B)`** | 实测抓出隐蔽双倍拷贝 Bug；精确拆出 `96 B list + 40 B map` 容器节点分配，作为 V2 对象池 + `string_view::assign` 的直接数据依据 |
| 6.1 | `std::string::erase` vs `Buffer` | 2 万条粘包（644 KB）含解析：`157.82 ms -> 0.729 ms`（**216.51x**，解析吞吐 **27.4M cmds/s**）；流式半包 140 万次：`25.37 ms -> 4.52 ms`（**5.62x**） | 验证双下标线性缓冲将 $O(N^2)$ 消费降至 $O(N)$，同时证明 `RespParser` 远非吞吐瓶颈 |
| 6.2 | `TCP_NODELAY` 与延迟 ACK 实测 | `write-write-read` 下关/开 `TCP_NODELAY`：P50 **`41.47 ms -> 0.042 ms`（降 987x）**，Avg `43.47 ms -> 0.055 ms`；单包 ping-pong 无 40 ms 阻塞；`redis-cli --latency` 均值 `0.56 ms` | 实证 Nagle 与 Linux 40 ms 延迟 ACK 的叠加机制，确立建连后默认开启 `TCP_NODELAY` |
| 7.1 | `SO_REUSEPORT` 连接分布均匀度 | 4 线程 `-c 64`（共 65 连接）：`12 / 13 / 24 / 16`（最大/最小 **2.00x**，偏离均值 **+47.7%**）；8 线程 129 连接：`13 ~ 21`（**1.62x**） | 实证内核四元组哈希静态分流的负载倾斜缺陷，作为 V2 演进主从 Reactor 的直接数据依据 |
| 7.2 | 线程数 vs CPU 核数（`perf stat`） | 4 vCPU 同机单线程压测端（`-P 16`）：1T 达 **558.7k QPS**（`604` 切换、`27` 迁移）；增至 8T 跌至 `270.6k/328.4k QPS`，切换 **10,048（16.6x）**、迁移 **2,167（80.3x）** | 量化超核线程数引发的调度迁移与跨核缓存抖动代价；印证 Day 19 必须用多线程压测端 + `taskset` 绑核隔离 |
| 8.1 | AOF 进分片锁的端到端代价 | 1T `-P 16` 纯 `SET`：AOF OFF **738.0k QPS** vs AOF ON (`everysec`) **412.4k QPS**（`-44.1%`，`+1.07 us/op`，P99 `5.79 ms`）；4T：`306.7k -> 269.9k QPS`（`-12.0%`，P99 `5.43 ms`） | 量化锁内追加 AOF 的真实用户态与后台协同开销，无 `fsync` 级尖刺；确立 V2 按分片/线程独立日志缓冲方向 |
| Day 19 | `redis-benchmark` 梯度与 Pipeline | 待补（1/16/64/256 并发 × `-P 1`/`-P 16` × 1/2/4 线程） | — |
| Day 20 | `perf stat` 与 CPU 火焰图 | 待补（IPC、Cache Miss 率、热点占比归因） | — |

---

## 模块级微基准与底层原理

### 存储引擎单线程特性与底层开销（`LRUCache`）

复现命令：

```bash
cmake --preset release && cmake --build --preset release --target lru_bench -j$(nproc)
taskset -c 0 ./build/release/lru_bench core
taskset -c 0 ./build/release/lru_bench mem15
taskset -c 0 ./build/release/lru_bench mem16
taskset -c 0 ./build/release/lru_bench rehash
python3 bench/lru_bench/plot_day8.py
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

![1M set Rehash Spikes](bench/results/lru_bench/rehash_spikes.png)

![1M set Latency Percentiles](bench/results/lru_bench/rehash_percentiles.png)

- **结论与对设计的影响**：无 `reserve` 时 `rehash` 引发高达 157.43 ms 的阻塞尖刺；在 `LRUCache` 构造函数中强制执行 `cache_.reserve(capacity)` 后，P99.9 降至 6.57 us，Max 尖刺削平 173 倍。

#### `steady_clock::now()` vDSO 时钟开销占比

- **问题**：每次 `get()` 均调用 `std::chrono::steady_clock::now()` 做惰性过期校验，是否会成为热路径性能瓶颈？
- **假设**：Linux x86-64 下 `steady_clock::now()` 走 vDSO 用户态读取 TSC，不陷入内核，占比应低于 10%。
- **实验方法**：连续调用 1000 万次 `steady_clock::now()` 计算单次均值；在 10 万条带 TTL 的 `LRUCache` 上执行 100 万次随机命中 `get()` 计算单次均值。
- **实测数据**：
  - `steady_clock::now()` 平均耗时：**32.56 ns**；
  - `LRUCache::get()` 平均耗时：**654.78 ns**；
  - 时钟调用占比：**4.97%**。

![Memory Overhead and Clock Cost](bench/results/lru_bench/memory_and_clock.png)

- **结论与对设计的影响**：时钟调用仅占 `get()` 耗时的不到 5%，V1 无需引入定时缓存时间戳增加实现复杂度与过期精度误差；同时 654.78 ns 的 `get()` 耗时反映出 10 万条目超出 L2 Cache 后，四级指针跳转（桶数组 -> 哈希节点 -> `list` 节点 -> 字符串堆内存）导致的 Cache Miss 才是核心瓶颈。

---

### 分片锁并发扩展、伪共享与局部性（`ShardedLRUCache`）

复现命令：

```bash
cmake --preset release && cmake --build --preset release --target sharded_lru_bench -j$(nproc)
./build/release/sharded_lru_bench --mode scaling
./build/release/sharded_lru_bench --mode false_sharing --threads 4
./build/release/sharded_lru_bench --mode false_sharing --threads 8
/usr/bin/time -v ./build/release/sharded_lru_bench --mode lock_1shard --threads 8
/usr/bin/time -v ./build/release/sharded_lru_bench --mode lock_32shard --threads 8
perf stat -e context-switches,cpu-migrations ./build/release/sharded_lru_bench --mode lock_1shard --threads 8
perf stat -e context-switches,cpu-migrations ./build/release/sharded_lru_bench --mode lock_32shard --threads 8
./build/release/sharded_lru_bench --mode locality --threads 8
python3 bench/sharded_lru_cache_bench/plot_day10.py
```

#### 1 分片全局锁 vs 32 分片锁多线程扩展

- **问题**：`LRUCache::get()` 需修改双向链表顺序，属于写操作，全局 `std::shared_mutex` 会退化为独占锁。将 Key 空间按哈希拆分至 32 个独立分片（每片独立 `LRUCache` + `std::mutex`）后，多线程吞吐提升幅度与单线程额外开销如何？
- **假设**：1 线程无竞争时两者持平；多线程下 1 分片全局锁因争抢出现吞吐倒退，32 分片可获得数倍吞吐提升。
- **实验方法**：预生成并预热 `100,000` 条记录（12B Key / 16B Value，容量预留 30% 余量防局部淘汰），执行固定 `4,000,000` 次随机操作（80% `get` / 20% `set`）；各线程使用独立 `xorshift64` 随机数生成器并由原子栅栏同步起跑，在 `1 / 2 / 4 / 8` 线程下对比 1 分片与 32 分片。
- **实测数据**：

| 并发线程数 | 1-Shard QPS (ops/s) | 32-Shard QPS (ops/s) | 32-Shard / 1-Shard | 1-Shard 耗时 (s) | 32-Shard 耗时 (s) |
| :--- | ---: | ---: | ---: | ---: | ---: |
| 1 | 1,017,779 | 1,052,171 | **1.03x** | 3.930 | 3.802 |
| 2 | 571,785 | 988,911 | **1.73x** | 6.996 | 4.045 |
| 4 | 372,496 | 1,339,253 | **3.60x** | 10.738 | 2.987 |
| 8 | 668,625 | 2,775,934 | **4.15x** | 5.982 | 1.441 |

![1-Shard vs 32-Shard Multi-Thread Scaling](bench/results/sharded_lru_cache_bench/scaling.png)

- **结论与对设计的影响**：
  - 1 线程下 32 分片无额外退化，因单片哈希表规模缩小 32 倍反而略快 3.4%；2、4 线程下 1 分片全局锁吞吐跌至单线程的 56.2% 与 36.6%；8 线程下 32 分片达到 **2.78M QPS**，为 1 分片的 **4.15x**（注：4 -> 8 线程两者均回升，系 4 vCPU 笔记本 KVM 环境下超线程隐藏部分访存停顿与宿主机频率爬升所致，后续独立复测 8 线程均稳定在 0.68M–0.70M vs 2.58M–2.70M）。
  - 确立 V1 存储后端采用固定 32 分片 `ShardedLRUCache`，以统计意义上的分片局部近似 LRU 换取多核并发吞吐。

#### 伪共享与 64B 缓存行对齐验证

- **问题**：连续排列的分片结构体若跨占同一条 64B 缓存行，不同核心访问独立分片时也会触发 MESI 缓存行失效。`alignas(64)` 的实际收益与内存开销如何？
- **假设**：短临界区高频写入场景下伪共享代价显著，`alignas(64)` 可大幅提升吞吐；真实 `LRUCache` 分片操作较重，伪共享占比会被部分稀释，但对齐仍具防御价值。
- **实验方法**：构造严格物理连续内存数组（隔离 `malloc` 间隔与 `std::deque` 分块），且**每线程仅访问各自专属槽位（逻辑锁竞争为 0）**：
  - 对照 A（纯净锁 + 计数器）：`UnalignedSlot { std::mutex; uint64_t; }`（48B）vs `alignas(64) AlignedSlot`（64B），4 / 8 线程各 500 万次加锁自增；
  - 对照 B（真实 `LRUCache` 分片）：无对齐 vs `alignas(64)` 的 `Shard { std::mutex; LRUCache; }`，每片 128 个热 Key，4 / 8 线程各 50 万次 `get()`。
- **实测数据**：

| 对照组 | 配置 | `sizeof` / `alignof` | 相邻元素共享 64B 行 | 4 线程 QPS (ops/s) | 8 线程 QPS (ops/s) |
| :--- | :--- | :--- | :---: | ---: | ---: |
| 纯净锁+计数器 | Unaligned | 48 B / 8 B | YES | 130,392,188 | 163,676,870 |
| 纯净锁+计数器 | `alignas(64)` | 64 B / 64 B | NO | **298,599,895 (2.29x)** | **249,293,603 (1.52x)** |
| 真实 `LRUCache` 分片 | Unaligned | 128 B / 8 B | YES | 42,251,160 | 54,137,673 |
| 真实 `LRUCache` 分片 | `alignas(64)` | 128 B / 64 B | NO | 34,821,674 | 53,610,426 |

![False Sharing Micro-Kernel vs Real Shard](bench/results/sharded_lru_cache_bench/false_sharing.png)

- **结论与对设计的影响**：
  - 逻辑锁竞争为 0 时，48B 无对齐槽位在 4 线程下因缓存行乒乓损失超一半吞吐，`alignas(64)` 带来 **2.29x** 提升（8 线程 1.52x）。
  - 真实 `Shard`（40B `std::mutex` + 88B `LRUCache`）恰好为 128 B，其尾部字段为只读 `capacity_`，加之 `get()` 本身的哈希与指针跳转稀释了外层缓存行开销，8 线程下两组差距 < 1%（4 线程 0.05s 极短耗时受 VM 调度波动影响）。
  - 加上 `alignas(64)` 后 `sizeof(Shard)` 仍为 128 B（**零额外内存占用**），因此在 `ShardedLRUCache::Shard` 中保留 `alignas(64)` 及 `static_assert` 断言，防止后续新增可写成员引发伪共享。

#### 锁竞争与 `futex` 上下文切换代价

- **问题**：8 线程下 1 分片全局锁较 32 分片损失近 4 倍吞吐，额外耗时消耗在何处？`std::mutex` 底层 `futex` 在操作系统指标上如何体现？
- **假设**：无竞争时 `std::mutex` 在用户态以原子指令完成加锁（快路径）；高竞争时抢锁失败将通过 `futex(FUTEX_WAIT / FUTEX_WAKE)` 陷入内核休眠与唤醒（慢路径），导致自愿上下文切换与内核态 CPU 耗时显著上升。
- **实验方法**：固定 8 线程、100,000 Key、`4,000,000` 次总操作（80% `get` / 20% `set`），分别用 `/usr/bin/time -v` 与 `perf stat -e context-switches,cpu-migrations` 统计 1 分片与 32 分片。
- **实测数据**：

| 观测工具 | 指标（8 线程，4M ops） | 1-Shard（全局锁） | 32-Shard（分片锁） | 变化幅度 |
| :--- | :--- | ---: | ---: | :--- |
| `/usr/bin/time -v` | 耗时 / Total QPS | 5.862 s / 682,362 ops/s | 1.481 s / 2,701,406 ops/s | **3.96x 吞吐** |
| `/usr/bin/time -v` | User CPU time | 6.63 s | 2.79 s | -2.38x |
| `/usr/bin/time -v` | **System CPU time** | **7.36 s（占总 CPU 52.6%）** | **1.49 s（占总 CPU 34.8%）** | **-4.94x（-79.8%）** |
| `/usr/bin/time -v` | **Voluntary context switches** | **901,583** | **66,664** | **-13.5x（-92.6%）** |
| `/usr/bin/time -v` | Involuntary context switches | 228,717 | 25,209 | -9.1x（-89.0%） |
| `perf stat` | 耗时 / Total QPS | 5.682 s / 703,955 ops/s | 1.551 s / 2,578,889 ops/s | **3.66x 吞吐** |
| `perf stat` | **Total `context-switches`** | **1,039,498** | **78,770** | **-13.2x（-92.4%）** |
| `perf stat` | `cpu-migrations` | 2,061 | 268 | -7.7x（-87.0%） |

![Lock Contention & Kernel futex Overhead](bench/results/sharded_lru_cache_bench/lock_contention.png)

- **结论与对设计的影响**：
  - 1 分片下 400 万次纯内存操作触发超 **103 万次上下文切换**（自愿切换 90.1 万次，约每 4 次操作切换 1 次），内核态耗时（7.36 s）超过用户态（6.63 s）；32 分片将自愿切换削减 **92.6%（13.5x）**、内核态耗时削减 **4.94x**，使绝大多数加锁回到用户态快路径。
  - 该结论直接约束后续接入 `AsyncAofLogger` 的临界区边界：`with_lock` 锁内仅允许执行内存修改与缓冲区 `memcpy`，禁止任何阻塞式 `write()` / `fsync()` 系统调用。

#### 工作集规模与 CPU Cache 局部性

- **问题**：32 分片大幅缓解锁竞争后，工作集从 L2 缓存扩大至 L3 乃至主存（DRAM）时，`get()` 吞吐与延迟如何退化？
- **假设**：`std::unordered_map + std::list + std::string` 在 `get()` 路径上需经历四级离散堆指针跳转（桶数组 -> 哈希节点 -> `list` 节点 -> 字符串内存），工作集超出 CPU 缓存后 LLC Miss 将导致吞吐显著下降。
- **实验方法**：固定 32 分片、8 线程、`4,000,000` 次 100% 命中 `get()`，按单条目 ~168.7 B 构造三档工作集：L2 档（2,000 keys，~0.3 MB）、L3 档（50,000 keys，~8.0 MB）、RAM 档（1,000,000 keys，~160.9 MB）。
- **实测数据**：

| 工作集档位 | Key 数量 | 估算内存占用 | 耗时 (s) | 总吞吐 QPS (ops/s) | 相对 L2 衰减 | 系统等效均值 (ns/op) | 单线程视角均值 (ns/op) |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| L2 | 2,000 | 0.3 MB | 0.2491 | **16,058,885** | 1.00x | 62.3 | ~498.2 |
| L3 | 50,000 | 8.0 MB | 0.8604 | **4,648,898** | **-3.45x** | 215.1 | ~1,720.8 |
| RAM | 1,000,000 | 160.9 MB | 2.2079 | **1,811,700** | **-8.86x** | 552.0 | ~4,415.7 |

![Working Set Size vs Cache Locality](bench/results/sharded_lru_cache_bench/cache_locality.png)

- **结论与对设计的影响**：
  - 并发与锁配置完全相同的前提下，工作集从 L2（0.3 MB）扩至主存级（160.9 MB）导致吞吐由 **16.06M 降至 1.81M QPS（衰减 8.86 倍）**，证明离散堆节点指针跳转的内存墙是大容量阶段的核心瓶颈。
  - 后续可通过侵入式链表 + 连续内存对象池 / 开放寻址扁平哈希表压缩指针跳转层级。

---

### 异步双缓冲 AOF 持久化对比（`AsyncAofLogger`）

复现命令：

```bash
cmake --preset release && cmake --build --preset release --target async_aof_logger_bench -j$(nproc)
./build/release/async_aof_logger_bench
python3 bench/async_aof_logger_bench/plot_aof_bench.py
```

#### 同步 `fsync`（`kAlways`）vs 异步双缓冲（`kEverySec` / `kNo`）

- **问题**：同步逐条落盘（`kAlways`）与独立后台线程双缓冲异步落盘（`kEverySec` / `kNo`）在写吞吐与前台 `append()` 延迟分位数上差距多大？
- **假设**：`kAlways` 每次写入受限于毫秒级 `fsync()`，吞吐将停留在百级 ops/s；双缓冲 `kEverySec` / `kNo` 将前台热路径收敛为纯内存追加，吞吐可提升数个数量级且 P99 落入亚微秒级。
- **实验方法**：在真实磁盘路径下写入固定 64 B RESP 风格写命令（含 4 B 长度头共 68 B/条），缓冲区交换阈值 64 KB；记录 `kAlways`（300 次）、`kEverySec`（200,000 次）与 `kNo`（200,000 次）的写吞吐与单次 `append()` 延迟分布。
- **实测数据**：

| 持久化策略 | 吞吐 (ops/s) | 带宽 (MB/s) | Avg (us) | P50 (us) | P99 (us) | P99.9 (us) | Max (us) |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `kAlways`（同步落盘） | 202 | 0.01 | 4,960.16 | 4,768.95 | 7,648.79 | 8,975.26 | 15,790.25 |
| `kEverySec`（异步双缓冲） | **7,516,469** | **487.44** | **0.08** | **0.04** | **0.08** | **2.99** | 571.12 |
| `kNo`（异步不主动刷盘） | 7,999,384 | 518.76 | 0.08 | 0.04 | 0.22 | 2.42 | 510.13 |

![Synchronous fsync vs Async Double-Buffered AOF](bench/results/async_aof_logger_bench/exp1_policy_comparison.png)

- **结论与对设计的影响**：
  - 真实磁盘下 `kAlways` 吞吐仅 `202 ops/s`、P99 达 `7.65 ms`；启用异步双缓冲后，`kEverySec` 吞吐跃升至 **7.52M ops/s**（提升 **37,210x**），前台 P99 延迟由 `7.65 ms` 降至 **`0.08 us`**，与 `kNo` 处于同一数量级。
  - 确立 V1 服务默认采用 **`FsyncPolicy::kEverySec` + 独立后台线程双缓冲**，并验证了后续在 `ShardedLRUCache::with_lock` 分片锁内调用 `aof.append()` 的延迟仅在数十纳秒级，不会拖垮多核并发吞吐。

#### `write()` vs `fsync()` 系统调用本质开销

- **问题**：单次 4 KB `::write()` 与单次 `::fsync()` 的真实耗时相差多少？该差距如何决定不同故障场景下的数据丢失边界？
- **假设**：`write()` 仅将用户态字节拷贝至内核 Page Cache（微秒级），`fsync()` 需等待物理介质落盘确认（毫秒级），两者应相差 2–3 个数量级。
- **实验方法**：对真实磁盘上的独立文件分别连续执行 2,000 次 4 KB `::write()`，以及 200 次「4 KB `::write()` 制造脏页后单独计时 `::fsync()`」，统计延迟分布。
- **实测数据**：

| 系统调用 | 吞吐 (ops/s) | Avg (us) | P50 (us) | P99 (us) | P99.9 (us) | Max (us) |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| `write(4KB)`（写 Page Cache） | 95,333 | **10.45** | **7.86** | 26.87 | 473.32 | 609.27 |
| `fsync()`（物理落盘） | 176 | **5,517.85** | **5,125.40** | 7,289.85 | 7,897.00 | 61,249.17 |

![4KB write() vs fsync() Cost](bench/results/async_aof_logger_bench/exp2_write_vs_fsync.png)

- **结论与对设计的影响**：
  - `fsync()` 均值（`5.52 ms`）为 4 KB `write()`（`10.45 us`）的 **`528x`**（P50 达 **`652x`**），且存在 `61.25 ms` 的长尾抖动；同期在 `/tmp`（`tmpfs` 内存文件系统）上对照测得 `fsync()` 仅 `0.33 us`（内核 `noop_fsync` 空返回），说明评估持久化性能必须在真实落盘文件系统上进行。
  - 从底层实证了故障丢失边界：`kill -9` 仅丢仍在用户态缓冲、未调用 `write()` 的数据（已进 Page Cache 不丢）；整机断电才会丢失已 `write()` 但尚未 `fsync()` 的数据（`kEverySec` 最多约 1 秒）。

#### 缓冲区交换阈值曲线（4 KB / 64 KB / 1 MB）

- **问题**：双缓冲交换阈值（`flush_threshold_`）取 `4 KB`、`64 KB`、`1 MB` 时，对前台写入吞吐与 P99 / P99.9 尾延迟有何影响？
- **假设**：过小的阈值会导致前台频繁触发换缓冲与 `cv_.notify_one()`，抬高 P99 尾延迟；增大阈值可摊薄唤醒与 `write()` 次数，但过大的阈值会扩大 `kill -9` 时的未写盘数据窗口。
- **实验方法**：固定 `FsyncPolicy::kEverySec`、200,000 条 64 B 记录（总计 ~13 MB），分别配置 `flush_threshold_` 为 `4 KB`、`64 KB`、`1 MB`，统计前台吞吐与尾延迟。
- **实测数据**：

| 缓冲区交换阈值 | 吞吐 (ops/s) | 带宽 (MB/s) | Avg (us) | P50 (us) | P99 (us) | P99.9 (us) | Max (us) |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `4 KB` | 6,533,368 | 423.69 | 0.12 | 0.03 | 0.61 | 6.73 | 2,694.73 |
| `64 KB` | 5,430,289 | 352.15 | 0.14 | 0.04 | **0.08** | **1.64** | 1,374.61 |
| `1 MB` | 7,487,423 | 485.56 | 0.09 | 0.04 | 0.10 | 3.03 | 1,269.68 |

![Flush Threshold vs Throughput & P99 Latency](bench/results/async_aof_logger_bench/exp3_batch_threshold.png)

- **结论与对设计的影响**：
  - `4 KB` 下每 ~60 条记录（1.67%）即触发一次换缓冲与条件变量唤醒，使 P99 恰好命中唤醒尖刺（`0.61 us`）、P99.9 达 `6.73 us`；
  - `64 KB` 将触发频率压低至 ~0.10%（每 ~963 条一次），P99 降至 **`0.08 us`**（降 7.6x）、P99.9 降至 **`1.64 us`**（降 4.1x），且相比 `1 MB` 阈值把进程强杀时用户态未 `write()` 的最大缓冲上限控制在 64 KB 以内。综合权衡后以 **`64 KB`** 作为 `AsyncAofLogger` 默认阈值。

---

### 网络 I/O 多路复用触发模式对比（`epoll` LT vs ET）

复现命令：

```bash
cmake --preset release && cmake --build --preset release --target epoll_echo_server -j$(nproc)
python3 bench/epoll_echo_bench/bench_epoll_echo.py build/release/epoll_echo_server
```

#### LT（每次 4 KB）vs ET（抽干至 `EAGAIN`）系统调用开销（`strace -c`）

- **问题**：在传输相同 64 KB 大载荷时，LT 模式（单次事件回调固定读取 4 KB）与 ET 模式（单次事件循环读取至 `EAGAIN`）在 `epoll_wait`、`read`、`accept4` 系统调用次数上差距多大？
- **假设**：LT 在每次读取 4 KB 后因内核接收缓冲区仍有残余字节，会被反复重新插入 `rdllist` 唤醒 `epoll_wait`（每 64 KB 约 16 次）；ET 在单次唤醒内循环抽干缓冲区，可大幅削减 `epoll_wait` 次数，代价是额外付出少量返回 `EAGAIN` 的探底 `read()` / `accept4()` 调用。
- **实验方法**：在 `strace -c -e trace=epoll_wait,epoll_pwait,read,write,accept4,epoll_ctl` 追踪下启动 `release` 构建的 `epoll_echo_server`（分别传入模式参数 `0` 与 `1`），由本地回环客户端（开启 `TCP_NODELAY`）分别发送 `1 × 64 KB` 与 `10 × 64 KB` 载荷并完整校验回显，采集两者的系统调用汇总表（含 1 次就绪探测连接、1 次测试连接及建连/断连日志产生的 ~4 次 stdout/stderr `write()`）。
- **实测数据**：

| 测试载荷 | 触发模式 | `epoll_wait`（`errors`） | `read`（`errors`） | `write` | `accept4`（`errors`） | `epoll_ctl` | 总系统调用数 |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| `1 × 64 KB` | LT（4 KB/次） | 20（0） | 22（0） | 20 | 2（0） | 5 | 69 |
| `1 × 64 KB` | ET（抽干至 `EAGAIN`） | **5（1）** | 22（0） | 20 | 4（2） | 5 | **56** |
| `10 × 64 KB` | LT（4 KB/次） | 164（0） | 166（0） | 164 | 2（0） | 5 | 501 |
| `10 × 64 KB` | ET（抽干至 `EAGAIN`） | **9（0）** | 171（5） | 164 | 4（2） | 5 | **353** |

- **结论与对设计的影响**：
  - `10 × 64 KB` 载荷下，LT 因每读 4 KB 即退回事件循环触发了 **164 次 `epoll_wait`**；ET 将 `epoll_wait` 压低至 **9 次（降幅 94.5% / 18.2x）**，总系统调用从 501 降至 353（降幅 29.5%）。
  - ET 的成本清晰反映在 `errors` 列中：`read` 多出 `5` 次 `EAGAIN` 探底返回、`accept4` 多出 `2` 次 `EAGAIN` 探底返回（每建立 1 次连接多 1 次）。在大包突发现象下，ET 收益远高于探底成本。

#### 无 `strace` 场景下的吞吐与 RTT 延迟对比

- **问题**：去除 `strace` 追踪开销后，LT（4 KB 读缓冲）与 ET（抽干至 `EAGAIN`）在小包（64 B）与大包（64 KB）、单连接与 16 并发连接下的真实吞吐与尾延迟表现如何？
- **假设**：当消息远小于 4 KB 读缓冲（64 B）时，LT 与 ET 的 `epoll_wait` 次数一致，但 ET 每次必须多付一次返回 `EAGAIN` 的 `read()`；当消息远大于 4 KB（64 KB）且多连接并发时，ET 减少重复 `epoll_wait` 与交替切分，吞吐与尾延迟应显著领先。
- **实验方法**：无 `strace` 下启动 `release` 构建的 `epoll_echo_server`，通过 Python 多线程客户端（开启 `TCP_NODELAY`，每连接预热后统计完整请求-回显 RTT）对比 `1 / 16` 并发 × `64 B / 64 KB` 载荷下的 QPS、带宽及 Avg / P50 / P99 延迟（注：Python 客户端受单进程 GIL 限制，本实验用于同条件下对比 LT 与 ET 的相对趋势，极限网络压测留待 `redis-benchmark`）。
- **实测数据**：

| 测试场景 | 吞吐 QPS (ops/s) | 带宽 (MB/s) | Avg (us) | P50 (us) | P99 (us) |
| :--- | ---: | ---: | ---: | ---: | ---: |
| `LT  1c  64B   (10k ops)` | **9,389** | **0.57** | **105.70** | **30.44** | **632.00** |
| `ET  1c  64B   (10k ops)` | 3,321 | 0.20 | 299.73 | 302.85 | 934.99 |
| `LT  1c  64KB  (500 ops)` | 1,429 | 89.33 | 691.29 | 660.64 | 2,223.00 |
| `ET  1c  64KB  (500 ops)` | **1,604** | **100.24** | **618.55** | **599.04** | **1,501.39** |
| `LT 16c  64B  (16k ops)` | 22,503 | 1.37 | 676.10 | 529.72 | **2,878.62** |
| `ET 16c  64B  (16k ops)` | **23,180** | **1.41** | **587.54** | **247.23** | 4,315.36 |
| `LT 16c  64KB (1.6k ops)` | 1,134 | 70.90 | 13,792.13 | 13,423.79 | 27,274.15 |
| `ET 16c  64KB (1.6k ops)` | **2,197** | **137.34** | **7,021.09** | **6,835.20** | **10,926.81** |

- **结论与对设计的影响**：
  - **小包路径（`1c 64B`）**：LT 以 `9,389 QPS`（P50 `30.44 us`）显著优于 ET（`3,321 QPS`，P50 `302.85 us`），原因是单条 64 B 请求在 4 KB 缓冲内可 1 次 `read()` 读完，ET 却必须额外执行第 2 次返回 `EAGAIN` 的 `read()` 系统调用。
  - **大包并发路径（`16c 64KB`）**：ET 吞吐达到 **`2,197 QPS / 137.34 MB/s`**，为 LT（`1,134 QPS / 70.90 MB/s`）的 **`1.94x`**，P99 延迟由 `27.27 ms` 降至 **`10.93 ms`（降幅 59.9%）**；LT 在该场景下的退化根源在于 4 KB 切片导致 16 条连接经历 16 轮交替 `epoll_wait` 唤醒与缓存局部性抖动。
  - **对未来 `EventLoop` / `Connection` 设计的指导**：KV 服务的绝大部分 RESP 请求为数十至数百字节的小包，实验证明 LT 的瓶颈并不在触发机制本身而在过小的 4 KB 单次读缓冲。因此后续网络层将采用工业界（Muduo / Redis）主流的 **LT + `readv` 搭配 64 KB 栈上临时缓冲区（`extraBuf`）** 方案——小包场景 1 次 `readv` 返回、省去 ET 每包必付的 `EAGAIN` 系统调用，大包场景单次 `readv` 即可吞下 64 KB+ 载荷，同时保留 LT 更高的状态机容错性。

---

### 协议解析与命令分发单请求堆分配剖析（`RespParser` + `CommandDispatcher`）

复现命令：

```bash
cmake --preset release && cmake --build --preset release --target dispatcher_alloc_bench -j$(nproc)
./build/release/dispatcher_alloc_bench
```

#### 单条 `SET` / `GET` 全链路 `operator new` 堆分配次数与字节归因

- **问题**：在稳态下（复用 `args` 与预留容量的 `out_buf`，无哈希表 `rehash`），一条请求从原始 RESP 字节流进入 `RespParser::parse`、经 `CommandDispatcher::dispatch` 执行到响应编码完成，共触发几次堆分配？每一笔分配的准确字节来源是什么？
- **假设**：复用 `args` 与 `out_buf` 后，解析与 RESP 响应编码阶段应为 0 次堆分配；`GET miss` 与 SSO 短值 `GET hit` 应为 0 次；长值 `GET hit` 应为 1 次（返回值 `std::optional<std::string>` 拷贝）；新插入 `SET` 应为 2 次（SSO 短键值：`list` 节点 + `unordered_map` 节点）或 4 次（长键值：再加 key/value 两次字符串分配）。
- **实验方法**：在独立 `release` 二进制中全局替换 `operator new` / `operator delete`（加 `__attribute__((noinline))` 规避 GCC 15 `-O3` 不对称内联引发的 `-Wmismatched-new-delete` 误报），通过 `thread_local` 作用域计数器仅统计预热后单次请求窗口内的分配次数与请求字节数，覆盖 `PING`、未知命令、SSO 短键值（`12B + 12B`）与 Heap 长键值（`32B + 32B`）的 `SET` 新插/覆盖与 `GET` 命中/未命中。
- **实测数据（含发现并修复 `ShardedLRUCache::set` 漏 `std::move` 前后对照）**：

| 请求场景 | 修复前（次数 / 字节） | 修复后（次数 / 字节） | 修复后逐字节来源拆解 |
| :--- | :---: | :---: | :--- |
| `PING` | 0 / 0 B | **0 / 0 B** | 零拷贝解析 + 零分配命令比较 + 复用 `out_buf` |
| `UNKNOWN (COMMAND DOCS)` | 0 / 0 B | **0 / 0 B** | 静态 `.rodata` 错误字面量直接 `append` |
| `SET new (12B+12B, SSO)` | 2 / 136 B | **2 / 136 B** | **`96 B`（`std::list<Node>`）+ `40 B`（`unordered_map` 节点，含 8B 缓存哈希）** |
| `SET upd (12B+12B, SSO)` | 0 / 0 B | **0 / 0 B** | 原地命中更新，SSO 零堆分配 |
| `GET hit (12B+12B, SSO)` | 0 / 0 B | **0 / 0 B** | `string_view` 异构查找 + 返回短串走 SSO |
| **`SET new (32B+32B, Heap)`** | **6 / 268 B** | **4 / 202 B** | `136 B`（两容器节点）+ **`2 × 33 B`**（`32B + '\0'` 的 key/value 堆分配） |
| **`SET upd (32B+32B, Heap)`** | **4 / 132 B** | **2 / 66 B** | `deal_with_SET` 构造 `std::string(args[1])` 与 `std::string(args[2])`（`2 × 33 B`） |
| `GET hit (32B+32B, Heap)` | 1 / 33 B | **1 / 33 B** | 返回 `std::optional<std::string>` 拷贝 32B value（`33 B`） |
| `GET miss (31B key, Heap)` | 0 / 0 B | **0 / 0 B** | 端到端验证 C++17 `string_view` 异构查找在全链路上 0 临时 key 堆分配 |

- **结论与对设计的影响**：
  - **实测抓出隐蔽深拷贝 Bug**：初测发现 `SET new (32B+32B)` 为 6 次（268 B）、`SET upd` 为 4 次（132 B），均比理论值多出精确的 **`2 × 33 B = 66 B`**；顺藤摸瓜排查定位到 `ShardedLRUCache::set` 按值接收 `std::string` 后转发给 `LRUCache::set` 时遗漏了 `std::move`，补齐 `std::move` 后 `SET new` 降至 **4 次（202 B，-33%）**、`SET upd` 降至 **2 次（66 B，-50%）**。
  - **确立 V2 热路径零/极低分配演进路线**：
    1. **写路径进一步降分配**：若将 `ShardedLRUCache::set` / `LRUCache::set` 改为接收 `std::string_view`，覆盖已有 key 时对现有 `it->value.assign(val)` 原地复用容量，可将 `SET upd (32B)` 由 `2 次` 直接压降至 **0 次**；
    2. **读路径消除返回值拷贝**：为 `ShardedLRUCache` 提供锁内回调编码接口（将命中的 `value` 视图直接 `append` 进 `out_buf`），可消除长值 `GET hit` 最后的 **1 次 `33 B`** 拷贝；
    3. **容器节点分配（`96 B + 40 B = 136 B`）**：占新写入固定开销的一半以上，与实验 1.2（单条目 7.27x 内存放大）及实验 2.4（Cache Miss 衰减 8.86x）相互印证，是 V2 引入连续内存对象池 + 侵入式链表的直接量化依据。

---

### 线性缓冲与 `TCP_NODELAY` 延迟机制验证（`Buffer` + `EventLoop`）

复现命令：

```bash
cmake --preset release && cmake --build --preset release --target buffer_bench mini_kv_server -j$(nproc)
taskset -c 0 ./build/release/buffer_bench
# 另起终端运行 mini_kv_server 6379 后执行：
python3 bench/buffer_bench/bench_tcp_nodelay.py 6379
timeout 5 redis-cli -p 6379 --latency
```

#### `std::string::erase(0, n)` vs `Buffer::retrieve(n)`（粘包与流式半包对比）

- **问题**：采用 `std::string::erase(0, consumed)` 逐条消费粘包数据（每次触发 $O(\text{剩余长度})$ 的 `memmove`）与 Muduo 风格的线性 `Buffer`（$O(1)$ 推进 `read_idx_`，读空复位、撞尾才 Compact）在粘包和长连接流式半包场景下差距多大？
- **假设**：粘包规模越大，`erase(0, n)` 的 $O(N^2)$ 搬移耗时将呈二次方恶化，而 `Buffer::retrieve(n)` 保持严格线性 $O(N)$；长连接流式半包下 `Buffer` 通过延迟 Compact 可显著摊薄 `memmove` 次数。
- **实验方法**：以标准 33 B RESP 命令 `*3\r\n$3\r\nSET\r\n$4\r\nkey1\r\n$4\r\nval1\r\n` 为单元，在单核绑核（`taskset -c 0`）与 `release` 构建下运行两组测试：
  - **Exp 1A（粘包批量消费）**：分别构造 `1,000 / 5,000 / 20,000` 条粘包（`32 KB / 161 KB / 644 KB`），对比「纯消费（`drain-only`）」与「串联 `RespParser::parse` 完整消费（`parse+drain`）」；
  - **Exp 1B（长连接流式半包）**：执行 `200,000` 轮「追加 8 条命令 → 消费 7 条留 1 条半包」（共 `1,400,000` 次消费），对比总耗时与单条均耗时。
- **实测数据**：

| 粘包批量场景（Exp 1A） | `std::string::erase(0, n)` (ms) | `Buffer::retrieve(n)` (ms) | 加速比 |
| :--- | ---: | ---: | ---: |
| `1,000 cmds (32 KB, drain-only)` | 0.346 | **0.001** | **436.88x** |
| `5,000 cmds (161 KB, drain-only)` | 11.650 | **0.004** | **2,877.99x** |
| `20,000 cmds (644 KB, drain-only)` | 165.965 | **0.012** | **13,589.24x** |
| `1,000 cmds (32 KB, parse+drain)` | 0.535 | **0.037** | **14.52x** |
| `5,000 cmds (161 KB, parse+drain)` | 8.214 | **0.260** | **31.54x** |
| `20,000 cmds (644 KB, parse+drain)` | 157.818 | **0.729** | **216.51x** |

| 长连接流式半包场景（Exp 1B，140 万次消费） | 总耗时 (ms) | 单条耗时 (ns/op) | 加速比 |
| :--- | ---: | ---: | ---: |
| `std::string::erase(0, n)` | 25.368 | 18.12 | 1.00x |
| `Buffer::retrieve(n) + Compact` | **4.517** | **3.23** | **5.62x** |

- **结论与对设计的影响**：
  - **二次方 vs 线性实证**：粘包从 1,000 条扩大到 20,000 条（20 倍）时，`erase(0, n)` 耗时从 `0.346 ms` 暴涨至 `165.965 ms`（**480 倍**，精确符合 $20^2 = 400$ 的 $O(N^2)$ 复杂度）；`Buffer::retrieve(n)` 仅从 `0.001 ms` 增至 `0.012 ms`，在含完整解析的 2 万条粘包下提速 **`216.51x`**，长连接流式半包下提速 **`5.62x`**。
  - **顺带验证 `RespParser` 解析吞吐**：`20,000` 条完整 RESP `SET` 命令解析 + 消费仅耗时 `0.729 ms`，等效解析吞吐达 **`27.43M cmds/s`（约 `36.5 ns/cmd`）**，远超网络系统调用与分片缓存上限，证明协议解析绝不是系统瓶颈。
  - 确立连接级输入/输出缓冲区采用双下标线性 `Buffer`（搭配 `readv` + 64 KB 栈上临时缓冲）。

#### `TCP_NODELAY` 对小包延迟的影响（Nagle 算法 × 延迟 ACK 实证）

- **问题**：关闭 `TCP_NODELAY`（启用 Nagle 算法）在什么具体发包模式下会触发 Linux 40 ms 延迟 ACK 停顿？单包请求-响应与连续小包拆分（`write-write-read`）表现有何本质不同？
- **假设**：纯一问一答（单包 `PING -> PONG`）中任一时刻在途仅 1 个小包，不满足 Nagle 扣包条件，关闭 `TCP_NODELAY` 不会出现 40 ms 停顿；而连续两次小 `send()` 再读响应（`write-write-read`）会触发“第 2 包等第 1 包 ACK + 对端延迟 ACK 40 ms”的经典死等。
- **实验方法**：启动 `release` 版 `mini_kv_server`（监听 `127.0.0.1:6379`，服务端默认开启 `TCP_NODELAY`），使用脚本分别测试单次 `send("*1\r\n$4\r\nPING\r\n")`（2,000 次）与拆成两次小 `send("*1\r\n")` + `send("$4\r\nPING\r\n")`（40 次）在 `TCP_NODELAY=1` 与 `TCP_NODELAY=0` 下的 RTT 分布，并辅以 `redis-cli -p 6379 --latency` 实测端到端延迟。
- **实测数据**：

| 测试模式 | Avg (ms) | P50 (ms) | P99 (ms) | Max (ms) |
| :--- | ---: | ---: | ---: | ---: |
| `Single-send PING (NODELAY=1)` | 0.143 | 0.029 | 1.059 | 8.981 |
| `Single-send PING (NODELAY=0)` | 0.035 | 0.027 | 0.319 | 1.537 |
| `Write-Write-Read (NODELAY=1)` | **0.055** | **0.042** | **0.293** | **0.293** |
| `Write-Write-Read (NODELAY=0)` | **43.468** | **41.467** | **69.381** | **69.381** |

- `redis-cli -p 6379 --latency`（389 samples）：`min: 0 ms, max: 3 ms, avg: 0.56 ms`。
- **结论与对设计的影响**：
  - 实测精准验证了 TCP 协议栈机制：纯一问一答（`Single-send PING`）下两组 P50 均在 `0.027–0.029 ms`（无 40 ms 阻塞）；一旦出现连续小包写入（`Write-Write-Read`），关闭 `TCP_NODELAY` 立刻撞上 Linux 40 ms 延迟 ACK 墙——P50 从 **`0.042 ms` 暴涨至 `41.467 ms`（放大 `987x`）**、Avg 从 `0.055 ms` 暴涨至 `43.468 ms`（放大 `790x`）。
  - 因此 `EventLoop::handle_accept()` 在接入每个客户端连接后必须默认开启 `TCP_NODELAY`，杜绝服务端连续发送响应分片或部分写恢复时触发 40 ms 尾延迟尖刺。

---

### `SO_REUSEPORT` 多 Reactor 连接分布与线程扩展分析（`mini_kv_server`）

复现命令：

```bash
cmake --preset release && cmake --build --preset release --target mini_kv_server -j$(nproc)
# 实验 7.1（连接分布）
./build/release/mini_kv_server --port 6379 --threads 4
# 另开终端：redis-benchmark -p 6379 -c 64 -n 100000 -t get -q

# 实验 7.2（线程数 vs 4 vCPU 核数，N = 1 / 2 / 4 / 8）
perf stat -e context-switches,cpu-migrations ./build/release/mini_kv_server --port 6379 --threads <N>
# 另开终端：redis-benchmark -p 6379 -c 64 -n 200000 -P 16 -r 10000 -t set,get -q
```

#### `SO_REUSEPORT` 内核四元组哈希连接分布均匀度

- **问题**：采用 `SO_REUSEPORT` 由内核直接向 $N$ 个 `EventLoop` 线程分发新连接时，各线程实际分摊的连接数是否均匀？在中小并发连接数下倾斜程度有多大？
- **假设**：内核 `SO_REUSEPORT` 按连接四元组哈希随机映射，不感知各线程当前实际负载，在几十到百余连接规模下会出现明显的统计方差（最大/最小连接数差距可达 1.5x–2.0x）。
- **实验方法**：分别启动 `--threads 4` 与 `--threads 8` 的 `mini_kv_server`，使用 `redis-benchmark -c 64` 压测完成后发送 `SIGINT` 优雅停机，统计并输出每个 Reactor 线程累计接入的 `accepted_count_`（含 1 条 `CONFIG GET` 启动探测连接）。
- **实测数据**：

| 服务端线程数 | 压测命令 | 总接入连接数 | 各线程连接分布 | 最小 / 最大 | 最大倾斜比（Max / Min） |
| :---: | :--- | :---: | :--- | :---: | :---: |
| 4 | `-c 64 -t get` | 65 | `12 / 13 / 24 / 16` | `12` / `24` | **2.00x**（最重超均值 +47.7%） |
| 2 | `-c 64 -t set,get` | 129 | `56 / 73` | `56` / `73` | 1.30x |
| 4 | `-c 64 -t set,get` | 129 | `31 / 34 / 32 / 32` | `31` / `34` | 1.10x |
| 8 | `-c 64 -t set,get` | 129 | `15 / 15 / 14 / 14 / 20 / 13 / 21 / 17` | `13` / `21` | **1.62x** |

- **结论与对设计的影响**：
  - 样本数较小时（4 线程 65 连接），单线程连接数出现 **2.00x 倾斜**（Thread 2 接入 24 条 vs Thread 0 仅 12 条）；8 线程 129 连接下同样存在 **1.62x 倾斜**（13 vs 21）。即便总连接数变大后统计方差收敛，内核哈希仍无法感知单条连接的真实 QPS 热度，也无法动态迁移热点长连接。
  - 这为面试 Q9 提供了直接实测证据：V1 用 `SO_REUSEPORT` 以极低实现复杂度换取零 `accept` 锁竞争与免跨线程回写，V2 则计划演进为主从 Reactor（MainReactor 统一接收 + 按活跃连接数/负载做应用层均衡分发）。

#### 线程数 vs CPU 核数（`--threads 1 / 2 / 4 / 8` + `perf stat`）

- **问题**：在 4 vCPU 虚拟机环境下，将服务端 Reactor 线程数从 `1` 增至 `2 / 4 / 8`（直至 2 倍核数），吞吐量、P50 延迟与内核上下文切换/跨核迁移指标如何变化？
- **假设**：线程数超过 4 vCPU 后无法获得额外物理算力，上下文切换与跨核迁移应急剧上升并拉低吞吐；同时若压测端 `redis-benchmark` 为默认单线程且与服务端共享同机 4 vCPU，过早增加服务端线程可能因客户端瓶颈与跨核缓存行抖动反而出现负扩展。
- **实验方法**：同机 4 vCPU 下用 `perf stat -e context-switches,cpu-migrations` 包裹 `release` 版 `mini_kv_server`（`--threads` 取 `1 / 2 / 4 / 8`），另开终端以默认单线程 `redis-benchmark -p 6379 -c 64 -n 200000 -P 16 -r 10000 -t set,get -q` 执行固定 40 万次请求，记录吞吐、P50 延迟及 `perf stat` 系统开销。
- **实测数据**：

| `--threads` | SET QPS (ops/s) | SET P50 (ms) | GET QPS (ops/s) | GET P50 (ms) | `context-switches` | `cpu-migrations` | User CPU (s) | Sys CPU (s) |
| :---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **1** | **546,448** | **1.199** | **558,659** | **1.087** | **604** | **27** | 0.281 | **0.371** |
| 2 | 409,836 | 1.319 | 396,825 | 1.311 | 3,992（6.6x） | 55（2.0x） | 0.366 | 0.515 |
| 4（= 核数） | 311,526 | 1.687 | 328,947 | 1.607 | 6,743（11.2x） | 986（36.5x） | 0.401 | 0.588 |
| 8（2× 核数） | 270,636 | 1.951 | 328,407 | 1.679 | **10,048（16.6x）** | **2,167（80.3x）** | 0.409 | **0.677** |

- **结论与对设计的影响**：
  - **单核已达 55.87 万 QPS**：`--threads 1` 时，服务端 1 个线程 + 压测端 1 个线程各自独占物理核，无跨核分片锁缓存行迁移（`context-switches` 仅 604、`cpu-migrations` 仅 27），40 万次请求总 CPU 仅 `0.652 s`，吞吐达 **`546k`（SET）/ `558k`（GET）QPS**——直观印证了为何 Redis 长期坚持单线程执行纯内存命令（面试 Q12）。
  - **为何增加线程在本组同机单客户端下反而吞吐下降**：① 默认单线程 `redis-benchmark` 自身发包速率先逼近上限，且与服务端共享仅有的 4 个 vCPU；② 服务端线程增至 2 / 4 / 8 后，完成完全相同的 40 万次请求，`context-switches` 暴涨 **16.6x**、`cpu-migrations` 暴涨 **80.3x**、内核态 `sys` 耗时增加 **+82.6%**（`0.371 s -> 0.677 s`），跨核共享 1 万热键分片锁的 MESI 缓存行同步与核间抢占直接吞噬了吞吐。
  - **压测方法论结论**：在 Day 19 正式端到端梯度压测中，必须启用 `redis-benchmark --threads` 多线程压测端、配合 `taskset` 将压测端与服务端物理绑核隔离，并在高并发无 Pipeline / 多客户端饱和场景下验证多 Reactor 的真实多核收益；同时服务端默认线程数不应超过可用 CPU 物理核数。

---

### AOF 进分片锁的端到端代价（`mini_kv_server`）

复现命令：

```bash
cmake --preset release && cmake --build --preset release --target mini_kv_server -j$(nproc)
# 对照组 A（不开 AOF，分别测 --threads 1 与 --threads 4）
./build/release/mini_kv_server --port 6379 --threads <1|4>
# 对照组 B（开启异步双缓冲 AOF everysec，在 ShardedLRUCache::with_lock 内追加）
rm -f ./build/aof_cost.aof
./build/release/mini_kv_server --port 6379 --threads <1|4> --aof ./build/aof_cost.aof --fsync everysec
# 另开终端统一压测：
redis-benchmark -p 6379 -c 64 -n 200000 -P 16 -r 10000 -t set
```

#### AOF OFF vs AOF ON（`with_lock` 锁内追加，`everysec`）

- **问题**：为保证多 Reactor 并发写同一 Key 时“内存生效顺序与 AOF 日志顺序严格一致”，将 `AsyncAofLogger::append()` 放入 `ShardedLRUCache::with_lock` 临界区内执行，在端到端全链路纯写（`SET` + Pipeline `-P 16`）下究竟会带来多少吞吐衰减与尾延迟代价？
- **假设**：锁内仅执行纯内存 `memcpy` 写入用户态双缓冲，不触发阻塞磁盘 I/O，因此不会出现毫秒级 `fsync()` 尾延迟毛刺；但热路径新增 RESP2 日志序列化、`aof.mtx_` 获取/释放以及后台线程持续 `write()`/`fsync()` 的 CPU 消耗，在单核高吞吐极限下会导致明显吞吐回落。
- **实验方法**：在同机 4 vCPU（`ext4` 真实磁盘）下，对 `release` 版 `mini_kv_server` 分别取 `--threads 1` 与 `--threads 4`，对比关闭 AOF 与开启 `--aof ./build/aof_cost.aof --fsync everysec` 时执行 200,000 次 `SET`（`-c 64 -P 16 -r 10000`）的 QPS 及完整延迟分位数。
- **实测数据**：

| 配置 | SET 吞吐 (QPS) | 相对 AOF OFF | 单请求摊销耗时 | Avg (ms) | P50 (ms) | P95 (ms) | P99 (ms) | Max (ms) |
| :--- | ---: | :---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `1T + AOF OFF` | **738,007.38** | 基准 | `1.36 us` | 1.076 | 0.743 | 2.823 | 4.167 | 8.167 |
| `1T + AOF ON (everysec)` | **412,371.12** | **-44.1%** | `2.43 us` (`+1.07 us`) | 2.323 | 2.095 | 4.375 | **5.791** | **9.159** |
| `4T + AOF OFF` | **306,748.47** | 基准 | `3.26 us` | 1.823 | 1.775 | 3.015 | 3.775 | 27.663 |
| `4T + AOF ON (everysec)` | **269,905.53** | **-12.0%** | `3.71 us` (`+0.45 us`) | 2.105 | 2.039 | 3.639 | **5.431** | **11.327** |

- **结论与对设计的影响**：
  - **单核高吞吐下锁内追加净成本约 `1.07 us/op`**：单线程纯内存 `SET` 在 `-P 16` 下高达 `738k QPS`（`1.36 us/op`），开启 AOF 后降至 `412k QPS`（`2.43 us/op`，-44.1%）。该 `+1.07 us` 增量来自三部分纯用户态与后台协同开销：① 每次写请求额外序列化约 40 B 的 RESP2 日志帧；② 锁内获取全局 `aof.mtx_` 与拷贝进双缓冲（含 4 字节长度头）；③ 后台刷盘线程以约 `18 MB/s` 持续执行 `write()` 与周期性 `fsync()` 对同机 CPU 的竞争。
  - **异步双缓冲成功隔离了磁盘 `fsync` 尖刺**：对比 Day 11 实测的单次磁盘 `fsync()`（`5.52 ms`，同步 `kAlways` 仅 `202 ops/s`），开启双缓冲异步 AOF 后全链路仍维持 **41.2 万 QPS（1T）/ 27.0 万 QPS（4T）**，且 `P99` 稳定在 `5.43–5.79 ms`、`Max` 仅 `9.16–11.33 ms`，未出现阻塞型尾延迟尖刺。
  - **4 线程降幅更小（-12.0%）及 V2 演进方向**：4 线程下由于 RESP2 序列化被多核分摊，单请求净增耗时仅 `+0.45 us`；但在更高核数与多客户端饱和写入场景下，所有 32 个分片在持锁期间共享同一把全局 `aof.mtx_` 会逐步成为串行化瓶颈。V2 演进方向为按分片（或按 Reactor 线程）维护独立无锁/分段日志缓冲，配合单调递增 LSN 归并落盘或 Group Commit。

---

## 端到端压测报告（`redis-benchmark`，Day 19 待补）

- 梯度矩阵：`1 / 16 / 64 / 256` 并发连接 × `-P 1` / `-P 16` × `--threads 1 / 2 / 4`
- Pipeline 系统调用摊薄统计（`strace -c -f`）

---

## 硬件性能剖析与瓶颈归因（`perf stat` 与火焰图，Day 20 待补）

- `perf stat -e cycles,instructions,cache-references,cache-misses,context-switches` 指标表
- CPU 火焰图热点拆解与 V2 优化路线图