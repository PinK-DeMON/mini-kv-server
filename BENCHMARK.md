# mini-kv-server 性能测试与底层原理报告

这份文档整理了 `mini-kv-server` 开发过程中做过的各模块微基准测试、底层机制验证实验，以及最终的端到端压测和 CPU 火焰图分析结果。

---

## 测试环境与构建配置

| 项目 | 参数 |
| :--- | :--- |
| CPU | AMD Ryzen 7 H 255（x86_64，Little Endian，4 vCPU，~3.79 GHz，单核 L2 Cache 1024 KB） |
| 虚拟化环境 | KVM 全虚拟化（Linux 虚拟机） |
| 操作系统与内核 | Ubuntu Linux，内核 `7.0.0-44-generic` |
| 编译器 | `g++ (Ubuntu 15.2.0-16ubuntu1) 15.2.0` |
| 构建配置 | CMake `release` preset（`-O2`，关闭 ASan / TSan） |
| 隔离与采样说明 | 单线程微基准都用 `taskset -c 0` 绑核运行；测内存 `VmRSS` 时拆成独立进程，避免 glibc `ptmalloc2` 缓存的空闲块影响统计 |
| 性能观测工具 | 已设置 `kernel.perf_event_paranoid=-1`。因为当前 KVM 虚拟机没有透传硬件 PMU，`cache-references` 和 `cache-misses` 显示为 `<not supported>`；不过内核软件事件（`context-switches`、`cpu-migrations`）、`/usr/bin/time -v` 和 `strace -c` 都可以正常使用 |
| 磁盘环境说明 | 所有 AOF 持久化实验都在真实磁盘目录（`build/`）下运行。最开始在 `/tmp` 下测时发现 `fsync()` 只有 `0.33 us`，后来排查出 `/tmp` 挂的是 `tmpfs` 内存盘，内核直接走了 `noop_fsync` 空返回，结果完全失真。不过 `build/` 底层仍是 KVM 虚拟磁盘，刷盘延迟还是会受宿主机磁盘策略影响 |

---

## 实验总览

| 编号 | 实验主题 | 核心实测数据 | 主要结论 |
| :--- | :--- | :--- | :--- |
| 1.1 | 视图键零拷贝查找堆分配 | 10 万次 40B 键查询：`std::string` 键触发 100,000 次 `malloc`，`string_view` 视图键为 **0 次** | 用 `unordered_map<string_view, ListIter>` 避开 C++17 不支持透明哈希带来的临时堆分配 |
| 1.2 | 单条目真实内存开销 | `15B+15B (SSO)`：168.71 B（5.62x）；`16B+16B (Heap)`：**232.71 B（7.27x）**，差值刚好 **64.00 B** | 节点级 `malloc` 和跨 SSO 阈值带来明显内存放大，也是后面 v2 换对象池和侵入式链表的依据 |
| 1.3 | `rehash` 尾延迟 | 100 万次 `set`：P99.9 `153.04 us -> 6.57 us`（降 23.3x），Max `157.43 ms -> 0.91 ms`（降 173x） | 构造时调用 `cache_.reserve(capacity)`，避免运行期扩容触发百毫秒级卡顿 |
| 1.4 | `steady_clock::now()` 开销 | `steady_clock::now()` 32.56 ns vs `get()` 654.78 ns（占比 **4.97%**） | vDSO 取时间开销占比很小，v1 没必要做时间缓存，瓶颈主要在内存访问局部性 |
| 2.1 | 分片锁多线程扩展 | 8 线程（80% `get` / 20% `set`）：1 分片 0.67M vs 32 分片 **2.78M QPS（4.15x）** | 放弃全局锁和读写锁，v1 用 32 分片局部近似 LRU 换取多核并发吞吐 |
| 2.2 | 伪共享与 64B 对齐 | 纯净锁计数（4T）：无对齐 130.4M vs `alignas(64)` **298.6M ops/s（2.29x）**；真实分片 `sizeof` 均为 128 B | 给 `Shard` 保留 `alignas(64)`（目前零额外内存开销），防止以后加可写字段时引入伪共享 |
| 2.3 | 锁竞争与 `futex` 切换 | 8 线程 400 万 ops：自愿切换 `901.6k -> 66.7k`（**-92.6%**），内核态耗时 `7.36 s -> 1.49 s`（**-4.94x**） | 验证了全局锁陷入内核 `futex` 阻塞的代价，因此限制 `with_lock` 临界区内只做纯内存操作 |
| 2.4 | 工作集与 Cache 局部性 | 32 分片 8 线程纯 `get`：L2 16.06M -> L3 4.65M（-3.45x）-> RAM **1.81M QPS（-8.86x）** | 离散堆节点指针跳转导致缓存未命中严重，指明了 v2 改用连续内存布局的方向 |
| 3.1 | 同步 vs 异步双缓冲 AOF | `kAlways` 202 ops/s（P99 `7.65 ms`）vs `kEverySec` **7.52M ops/s（P99 `0.08 us`）** | 双缓冲把毫秒级刷盘移出前台热路径，吞吐提升约 **3.72 万倍** |
| 3.2 | `write()` vs `fsync()` 开销 | 4 KB `write()` 均值 `10.45 us`（P50 `7.86 us`）vs `fsync()` 均值 **`5.52 ms`（528x）** | 写 Page Cache 和真正物理落盘相差近 3 个数量级，借此理清了 `kill -9` 与整机断电的丢数据边界 |
| 3.3 | AOF 批量阈值曲线 | 阈值 `4 KB -> 64 KB -> 1 MB`：P99 `0.61 us -> 0.08 us -> 0.10 us`，P99.9 `6.73 -> 1.64 us` | 默认选 **64 KB** 作为交换阈值，兼顾较低的尾延迟、唤醒摊薄和进程崩溃时的丢失窗口 |
| 4.1 | `epoll` LT vs ET 系统调用次数 | `10 × 64 KB`：`epoll_wait` 从 `164` 降到 **`9`（-94.5% / 18.2x）**，总调用 `501 -> 353`（-29.5%） | ET 循环读空大幅减少了 `epoll_wait` 次数，但每次读空会多出返回 `EAGAIN` 的系统调用 |
| 4.2 | `epoll` LT vs ET 吞吐与延迟 | `1c 64B` 下 LT 更优（9.39k vs 3.32k）；`16c 64KB` 下 ET 吞吐达 **`1.94x`**、P99 降 **`59.9%`** | 网络层选用 **LT + 64 KB `readv` 栈上临时缓冲**，小包不付多余 `EAGAIN`，大包也能尽量一次读完 |
| 5.1 | 单请求全链路堆分配（`operator new`） | `PING`/`GET miss`/`GET SSO` 均为 **0 次**；修掉 `ShardedLRUCache::set` 漏 `std::move` 后，`SET new (32B)` 由 `6 次 (268 B)` 降为 **`4 次 (202 B)`**，`SET upd` 由 `4 次 (132 B)` 降为 **`2 次 (66 B)`** | 统计时意外抓出了一个多余拷贝 bug；同时摸清了 `96 B list + 40 B map` 节点开销，方便 v2 针对性优化 |
| 6.1 | `std::string::erase` vs `Buffer` | 2 万条粘包（644 KB）含解析：`157.82 ms -> 0.729 ms`（**216.51x**，解析吞吐 **27.4M cmds/s**）；流式半包 140 万次：`25.37 ms -> 4.52 ms`（**5.62x**） | 双下标线性缓冲把 $O(N^2)$ 挪数据降成 $O(N)$，同时也验证了 `RespParser` 远不是性能瓶颈 |
| 6.2 | `TCP_NODELAY` 与延迟 ACK | `write-write-read` 下关/开 `TCP_NODELAY`：P50 **`41.47 ms -> 0.042 ms`（降 987x）**，Avg `43.47 ms -> 0.055 ms`；单包 ping-pong 无 40 ms 停顿；`redis-cli --latency` 均值 `0.56 ms` | 验证了 Nagle 算法叠加 Linux 40 ms 延迟 ACK 的触发条件，建连后默认开启 `TCP_NODELAY` |
| 7.1 | `SO_REUSEPORT` 连接分布 | 4 线程 `-c 64`（共 65 连接）：`12 / 13 / 24 / 16`（最大/最小 **2.00x**，最高超均值 **+47.7%**）；8 线程 129 连接：`13 ~ 21`（**1.62x**） | 内核按四元组哈希分流在小连接数下容易倾斜，后面 v2 打算改为主从 Reactor |
| 7.2 | 线程数 vs CPU 核数（`perf stat`） | 4 vCPU 同机单线程压测端（`-P 16`）：1T 达 **558.7k QPS**（`604` 切换、`27` 迁移）；8T 跌至 `270.6k/328.4k QPS`，切换 **10,048（16.6x）**、迁移 **2,167（80.3x）** | 线程数超核会带来大量调度迁移和跨核缓存抖动；也说明正式端到端压测必须用多线程压测端并做绑核隔离 |
| 8.1 | AOF 进分片锁的端到端开销 | 1T `-P 16` 纯 `SET`：AOF OFF **738.0k QPS** vs AOF ON (`everysec`) **412.4k QPS**（`-44.1%`，`+1.07 us/op`，P99 `5.79 ms`）；4T：`306.7k -> 269.9k QPS`（`-12.0%`，P99 `5.43 ms`） | 锁内追加没有引入毫秒级 `fsync` 卡顿，但高写入下受全局锁和后台线程影响；v2 计划拆分为按分片/线程独立缓冲 |
| 9.1 | 隔离核多 Reactor 梯度压测（`redis-benchmark`） | 64B Payload 核隔离（`-P 16`）：`1T -> 2T -> 4T` SET 为 **132.9k -> 260.8k (1.96x) -> 394.5k QPS (2.97x)**，GET 为 `159.2k -> 390.6k (2.45x)`；单连接 `-P 16` 加速 **14.55x** | 排除压测端瓶颈后验证了多 Reactor 的正扩展能力，同时也测出了并发过载拐点（`-c 256`）和后台 AOF 抢核问题 |
| 9.2 | Pipeline 系统调用摊薄（`strace -c`） | 50,000 次 `SET`：`-P 1` vs `-P 16` 让 `sendto` 从 `50,001` 降到 `3,126`（**16.00x**）、`readv` 从 `50,018` 降到 `3,143`（**15.91x**）、平均网络 syscall 从 `2.07` 降到 `0.13 次/请求`（**-93.7%**） | 验证了 `handle_read` 批量聚合 `reply_buf_` 单次发包的效果，且快路径下全程零次多余 `EPOLL_CTL_MOD` |
| 10.1 | CPU 火焰图与热点分析（`perf`） | `2T -c 64 -P 16 -d 64 SET`（6,873 样本，0 丢样）：`send` **48.22%**、`deal_with_SET` **39.33%**（含哈希查找 `14.66%`、64B 临时串分配/锁唤醒约 `11.9%`、分片锁 `5.97%`、`list::splice` `3.00%`）、`readv` **4.98%**、`RespParser` **2.33%** | 网络发包占了近一半 CPU；业务侧主要瓶颈在哈希节点跳转和 64B 临时串分配，协议解析和读路径占比都很小 |

---

## 模块级微基准与底层原理实验

### 1. 存储引擎单线程特性（`LRUCache`）

复现命令：

```bash
cmake --preset release && cmake --build --preset release --target lru_bench -j$(nproc)
taskset -c 0 ./build/release/lru_bench core
taskset -c 0 ./build/release/lru_bench mem15
taskset -c 0 ./build/release/lru_bench mem16
taskset -c 0 ./build/release/lru_bench rehash
python3 bench/lru_bench/plot_day8.py
```

#### 1.1 视图键零拷贝查找与堆分配对比

C++17 的 `std::unordered_map<std::string, ...>` 还不支持 C++20 的透明哈希（heterogeneous lookup），如果手里只有一个 `std::string_view`，去查表就不得不先构造一个临时 `std::string`，一旦 key 长度超过 SSO 阈值就会触发堆分配。在 `LRUCache` 里，我让 `std::list<Node>` 独占 `std::string key`，哈希表则存 `std::unordered_map<std::string_view, ListIter>` 指向对应的 `Node::key`。

为了确认这套做法确实消除了查找时的堆分配，测试代码重载了全局 `operator new` 来统计分配次数：构造一个 40 字节的长键（远超 15B SSO 阈值）并配上短值 `"v"`（避免返回值本身触发堆分配），连续做 100,000 次命中查询。

实测结果很直接：
- 传统 `std::unordered_map<std::string, int>`（调用 `find(std::string(sv))`）：**100,000 次**堆分配；
- 本项目的 `LRUCache::get(sv)`：**0 次**堆分配。

这样既在 C++17 下省掉了查询路径上的临时分配，又少存了一份 `std::string key`。代价是生命周期管理必须小心，代码里需要严格守住四条顺序规则：删除节点时先删 map 再删 list；插入后视图必须绑定到 `it->key`；复用淘汰节点时先 `extract` 出来，改完 `it->key` 再重新绑定；类成员里把 `cache_list_` 声明在 `cache_` 前面（保证析构顺序相反）并禁止拷贝。

#### 1.2 单条目真实内存开销与 SSO 阈值

用 `std::list<Node>` 加 `std::unordered_map` 实现 LRU 虽然代码直观，但每个链表节点、哈希节点和长字符串都要单独 `malloc`，实际占用的物理内存会比有效数据大不少。为了摸清到底放大了多少，同时验证 GCC `libstdc++` 在 15 字节与 16 字节处的 SSO（Short String Optimization）分界，这里起了两个独立进程，分别往 `LRUCache(1'000'000)` 里插入 100 万条 `15B+15B` 和 `16B+16B` 记录，读取 `/proc/self/status` 中的 `VmRSS` 增量。

| 载荷规格 | 有效载荷 | `VmRSS` 增量（100 万条） | 单条目真实占用 | 内存放大倍数 |
| :--- | :---: | :---: | :---: | :---: |
| `15B key + 15B value`（SSO） | 30 B | 160.89 MB | **168.71 B** | 5.62x |
| `16B key + 16B value`（Heap） | 32 B | 221.93 MB | **232.71 B** | 7.27x |

可以看到，key 和 value 各自仅仅多出 1 个字节、跨过 15B 的 SSO 上限后，单条记录的内存占用正好增加了 **`64.00 B`**——因为字符串末尾还要存 `'\0'`，两次 `malloc(17)` 在 64 位 glibc `ptmalloc2` 下各对应一个 32 字节的最小 chunk（`32B × 2`）。整体 7.27 倍的内存放大主要来自链表节点、哈希表节点和堆字符串各自独立的 `malloc` 头与指针字段，这也是后面 v2 打算换成「定长对象池 + 侵入式双向链表」的主要原因。

#### 1.3 `rehash` 引起的写路径尾延迟

如果不在构造 `LRUCache` 时预留哈希表桶数组，写入过程中容量增长就会不断触发 `unordered_map` 全表 `rehash`，在写路径上制造很长的毛刺。实验提前准备好 100 万条 `16B+16B` 键值，逐条用 `steady_clock::now()` 记录无 `reserve` 和构造期 `reserve(capacity)` 两种情况下每次 `set()` 的纳秒耗时，并按每 1000 次操作统计窗口最大延迟。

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

没有 `reserve` 时，扩容 `rehash` 最高卡了 `157.43 ms`，P99.9 也达到了 `153.04 us`。在 `LRUCache` 构造函数里加上 `cache_.reserve(capacity)` 之后，P99.9 降到了 `6.57 us`，最大延迟压低了 173 倍。

#### 1.4 `steady_clock::now()` 的调用开销占比

因为每次 `get()` 都会调用 `std::chrono::steady_clock::now()` 做惰性过期判断，一开始有点担心高频取时间会不会拖慢读路径。不过在 Linux x86-64 下 `steady_clock::now()` 走 vDSO 直接在用户态读 TSC，不需要陷入内核。这里专门测了一组对比：连续调用 1000 万次 `steady_clock::now()` 算单次均值，再在 10 万条带 TTL 的 `LRUCache` 上随机跑 100 万次命中 `get()` 算均值。

- `steady_clock::now()` 平均耗时：**32.56 ns**；
- `LRUCache::get()` 平均耗时：**654.78 ns**；
- 时钟调用占比：**4.97%**。

![Memory Overhead and Clock Cost](bench/results/lru_bench/memory_and_clock.png)

取时间还不到整个 `get()` 耗时的 5%，所以 v1 完全没必要引入定时缓存时间戳，那样反而徒增复杂度还会降低过期精度。反倒是 `get()` 本身要 `654.78 ns` 更值得注意——10 万条记录已经超出了单核 1 MB 的 L2 Cache，一次查找要经过四级指针跳转（桶数组 -> 哈希节点 -> `list` 节点 -> 字符串堆内存），大部分时间其实都花在 Cache Miss 上了。

---

### 2. 分片锁并发扩展、伪共享与缓存局部性（`ShardedLRUCache`）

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

#### 2.1 1 分片全局锁 vs 32 分片锁多线程扩展

`LRUCache::get()` 命中后要调整双向链表节点位置，本质上是写操作，所以用全局 `std::shared_mutex` 并没有意义，只会退化成独占锁。为了支持多线程并发，这里按 key 的哈希值拆成了 32 个独立分片（每片自带一个 `LRUCache` 和 `std::mutex`）。

测试预热了 `100,000` 条记录（12B Key / 16B Value，容量多留 30% 余量避免局部淘汰干扰），总共执行 `4,000,000` 次随机操作（80% `get` / 20% `set`）。每个线程使用独立的 `xorshift64` 随机数生成器，并通过原子栅栏对齐起跑，对比 `1 / 2 / 4 / 8` 线程下 1 分片和 32 分片的表现。

| 并发线程数 | 1-Shard QPS (ops/s) | 32-Shard QPS (ops/s) | 32-Shard / 1-Shard | 1-Shard 耗时 (s) | 32-Shard 耗时 (s) |
| :--- | ---: | ---: | ---: | ---: | ---: |
| 1 | 1,017,779 | 1,052,171 | **1.03x** | 3.930 | 3.802 |
| 2 | 571,785 | 988,911 | **1.73x** | 6.996 | 4.045 |
| 4 | 372,496 | 1,339,253 | **3.60x** | 10.738 | 2.987 |
| 8 | 668,625 | 2,775,934 | **4.15x** | 5.982 | 1.441 |

![1-Shard vs 32-Shard Multi-Thread Scaling](bench/results/sharded_lru_cache_bench/scaling.png)

从结果来看：
- 单线程无竞争时，32 分片并没有带来额外开销，反而因为每张子哈希表缩小到了原来的 1/32、局部性更好，比单分片略快 3.4%。
- 线程数加到 2 和 4 时，1 分片全局锁争抢很严重，吞吐分别掉到了单线程的 56.2% 和 36.6%；8 线程下 32 分片跑到了 **2.78M QPS**，是 1 分片的 **4.15 倍**。
- 另外可以注意到 4 线程切到 8 线程时两组吞吐都有回升，这主要是笔记本 4 vCPU KVM 环境下，更多线程叠加超线程隐藏了一部分访存停顿，同时宿主机 CPU 睿频也会抬高；后面单独复测 8 线程，结果基本稳定在 0.68M–0.70M vs 2.58M–2.70M。

基于这组数据，v1 最终选定固定 32 分片的 `ShardedLRUCache`，用分片局部的近似 LRU 来换取多核吞吐。

#### 2.2 伪共享与 64 字节缓存行对齐验证

如果数组里相邻的分片结构体刚好落在同一条 64 字节缓存行里，即使不同核心访问的是完全不同的分片，写入时也会触发 MESI 缓存行失效（伪共享）。为了看清 `alignas(64)` 到底有多大作用，我构造了一段严格物理连续的数组（避免 `malloc` 间隔或 `std::deque` 分块掩盖现象），并且让**每个线程只操作自己的专属槽位（完全没有逻辑锁竞争）**，分两组测试：

- 对照 A（纯净锁 + 计数器）：`UnalignedSlot { std::mutex; uint64_t; }`（48 B）对比 `alignas(64) AlignedSlot`（64 B），4 / 8 线程各自加锁自增 500 万次；
- 对照 B（真实 `LRUCache` 分片）：不对齐 vs `alignas(64)` 的 `Shard { std::mutex; LRUCache; }`，每片 128 个热 Key，4 / 8 线程各跑 50 万次 `get()`。

| 对照组 | 配置 | `sizeof` / `alignof` | 相邻元素共享 64B 行 | 4 线程 QPS (ops/s) | 8 线程 QPS (ops/s) |
| :--- | :--- | :--- | :---: | ---: | ---: |
| 纯净锁+计数器 | Unaligned | 48 B / 8 B | YES | 130,392,188 | 163,676,870 |
| 纯净锁+计数器 | `alignas(64)` | 64 B / 64 B | NO | **298,599,895 (2.29x)** | **249,293,603 (1.52x)** |
| 真实 `LRUCache` 分片 | Unaligned | 128 B / 8 B | YES | 42,251,160 | 54,137,673 |
| 真实 `LRUCache` 分片 | `alignas(64)` | 128 B / 64 B | NO | 34,821,674 | 53,610,426 |

![False Sharing Micro-Kernel vs Real Shard](bench/results/sharded_lru_cache_bench/false_sharing.png)

结果挺有意思：
- 在短临界区的对照 A 里，虽然没有任何逻辑竞争，但 48B 未对齐结构体在 4 线程下因为缓存行来回失效直接损失了一半以上的吞吐，加上 `alignas(64)` 后直接提速 **2.29 倍**（8 线程下是 1.52 倍）。
- 到了真实 `Shard`（40B `std::mutex` + 88B `LRUCache`），它本身的大小刚好凑成 128 B，而且尾部是只读的 `capacity_` 字段，再加上 `get()` 里面的哈希计算和指针跳转占了大头，所以外层缓存行的影响被稀释了——8 线程下两组差距不到 1%（4 线程那组总共只跑了 0.05s，受虚拟机调度波动比较明显）。
- 因为加上 `alignas(64)` 后 `sizeof(Shard)` 依然是 128 B，**没有任何额外内存代价**，所以我还是在 `ShardedLRUCache::Shard` 上保留了 `alignas(64)` 和 `static_assert`，防止以后往 `Shard` 里加可写统计字段时不小心踩进伪共享的坑。

#### 2.3 锁竞争与 `futex` 上下文切换开销

前面看到 8 线程下 1 分片比 32 分片慢了接近 4 倍，为了弄清楚多花的时间到底去哪了，这里固定 8 线程、100,000 Key、4,000,000 次操作（80% `get` / 20% `set`），分别用 `/usr/bin/time -v` 和 `perf stat -e context-switches,cpu-migrations` 看一下操作系统层面的指标。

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

无竞争时 `std::mutex` 在用户态一条原子指令就能拿锁，可一旦争抢起来，抢不到锁的线程就会通过 `futex(FUTEX_WAIT / FUTEX_WAKE)` 陷入内核休眠和唤醒。从表里可以看到，1 分片下 400 万次纯内存操作竟然引发了超过 **103 万次上下文切换**（自愿切换 90.1 万次，差不多每 4 次操作切一次），内核态耗时（7.36 s）甚至超过了用户态（6.63 s）。换成 32 分片后，自愿切换减少了 **92.6%（13.5 倍）**，内核态耗时降到原来的约 1/5，大多数加锁重新回到了用户态快路径。

这也提醒了我后面接 `AsyncAofLogger` 时一定要守住临界区边界：`with_lock` 锁内只能做内存操作和缓冲区 `memcpy`，绝不能出现阻塞式的 `write()` 或 `fsync()`。

#### 2.4 工作集大小与 CPU Cache 局部性

解决完锁竞争之后，接下来测试工作集变大时缓存未命中对性能的影响。实验固定 32 分片、8 线程，执行 `4,000,000` 次 100% 命中的 `get()`，按前面测出的单条目 ~168.7 B 构造了三个档位：能放进 L2 的 2,000 keys（~0.3 MB）、落在 L3 的 50,000 keys（~8.0 MB），以及彻底溢出到主存的 1,000,000 keys（~160.9 MB）。

| 工作集档位 | Key 数量 | 估算内存占用 | 耗时 (s) | 总吞吐 QPS (ops/s) | 相对 L2 衰减 | 系统等效均值 (ns/op) | 单线程视角均值 (ns/op) |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| L2 | 2,000 | 0.3 MB | 0.2491 | **16,058,885** | 1.00x | 62.3 | ~498.2 |
| L3 | 50,000 | 8.0 MB | 0.8604 | **4,648,898** | **-3.45x** | 215.1 | ~1,720.8 |
| RAM | 1,000,000 | 160.9 MB | 2.2079 | **1,811,700** | **-8.86x** | 552.0 | ~4,415.7 |

![Working Set Size vs Cache Locality](bench/results/sharded_lru_cache_bench/cache_locality.png)

线程数和锁配置完全一样，仅仅是数据量从 0.3 MB 涨到 160.9 MB，吞吐就从 **16.06M 掉到了 1.81M QPS（下降 8.86 倍）**。主要原因还是 `std::unordered_map + std::list + std::string` 这种组合在堆上分配了大量零散节点，一次 `get()` 涉及四级指针跳转，数据超出 LLC 之后每次跳转基本都在等主存。后面想进一步提速，得靠侵入式链表、连续内存对象池和开放寻址扁平哈希表把跳转层级压下去。

---

### 3. 异步双缓冲 AOF 持久化实验（`AsyncAofLogger`）

复现命令：

```bash
cmake --preset release && cmake --build --preset release --target async_aof_logger_bench -j$(nproc)
./build/release/async_aof_logger_bench
python3 bench/async_aof_logger_bench/plot_aof_bench.py
```

#### 3.1 同步 `fsync`（`kAlways`）vs 异步双缓冲（`kEverySec` / `kNo`）

这一组实验对比每条同步刷盘（`kAlways`）和独立后台线程双缓冲异步刷盘（`kEverySec` / `kNo`）在前台写吞吐与延迟上的差距。测试在真实磁盘路径下写入固定 64 B 的 RESP 风格命令（加上 4 B 长度头共 68 B/条），双缓冲交换阈值设为 64 KB，分别记录 `kAlways`（300 次）、`kEverySec`（200,000 次）和 `kNo`（200,000 次）下 `append()` 的吞吐与延迟分位数。

| 持久化策略 | 吞吐 (ops/s) | 带宽 (MB/s) | Avg (us) | P50 (us) | P99 (us) | P99.9 (us) | Max (us) |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `kAlways`（同步落盘） | 202 | 0.01 | 4,960.16 | 4,768.95 | 7,648.79 | 8,975.26 | 15,790.25 |
| `kEverySec`（异步双缓冲） | **7,516,469** | **487.44** | **0.08** | **0.04** | **0.08** | **2.99** | 571.12 |
| `kNo`（异步不主动刷盘） | 7,999,384 | 518.76 | 0.08 | 0.04 | 0.22 | 2.42 | 510.13 |

![Synchronous fsync vs Async Double-Buffered AOF](bench/results/async_aof_logger_bench/exp1_policy_comparison.png)

真实磁盘下，`kAlways` 每写一条都要等一次毫秒级 `fsync()`，吞吐只有 `202 ops/s`，P99 达到 `7.65 ms`。换成双缓冲后，前台只需要往内存缓冲区追加，由后台线程批量落盘，`kEverySec` 吞吐提到了 **7.52M ops/s**（提升约 **37,210 倍**），P99 降到 **`0.08 us`**，和 `kNo` 基本是一个量级。这也说明默认选 `FsyncPolicy::kEverySec` 搭配双缓冲是合理的，而且把 `aof.append()` 放进 `ShardedLRUCache::with_lock` 分片锁里，单次调用本身只有几十纳秒，不会拖慢锁竞争。

#### 3.2 `write()` 与 `fsync()` 的开销差距

为了看清内核写 Page Cache 和真正刷盘到底差多少，这里单独对真实磁盘上的文件做了两组测试：连续执行 2,000 次 4 KB 的 `::write()`，以及 200 次「先 `write(4KB)` 制造脏页，再单独对 `::fsync()` 计时」。

| 系统调用 | 吞吐 (ops/s) | Avg (us) | P50 (us) | P99 (us) | P99.9 (us) | Max (us) |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| `write(4KB)`（写 Page Cache） | 95,333 | **10.45** | **7.86** | 26.87 | 473.32 | 609.27 |
| `fsync()`（物理落盘） | 176 | **5,517.85** | **5,125.40** | 7,289.85 | 7,897.00 | 61,249.17 |

![4KB write() vs fsync() Cost](bench/results/async_aof_logger_bench/exp2_write_vs_fsync.png)

`fsync()` 平均要 `5.52 ms`，是 4 KB `write()`（`10.45 us`）的 **528 倍**（P50 相差 **652 倍**），并且偶尔会出现 `61.25 ms` 的长尾抖动。顺带一提，之前在 `/tmp`（`tmpfs`）上做对照时 `fsync()` 测出来只有 `0.33 us`，就是因为内存文件系统走了 `noop_fsync` 直接返回，所以持久化测试一定要确认目录挂在真实磁盘上。

这组数字也对应着两种故障下的数据丢失边界：如果是进程被 `kill -9` 杀掉，已经 `write()` 进内核 Page Cache 的数据不会丢，只会丢还留在用户态缓冲区里的那部分；只有整机掉电或内核崩溃时，才会丢失已经 `write()` 但还没来得及 `fsync()` 的数据（`kEverySec` 模式下最多大约 1 秒）。

#### 3.3 双缓冲交换阈值对比（4 KB / 64 KB / 1 MB）

双缓冲的交换阈值（`flush_threshold_`）设太小，前台会频繁切换缓冲区并唤醒后台线程，拖累尾延迟；设太大，进程异常退出时留在用户态缓冲区里未 `write()` 的数据又会变多。这里固定 `FsyncPolicy::kEverySec`，写入 200,000 条 64 B 记录（总计 ~13 MB），对比 `4 KB`、`64 KB` 和 `1 MB` 三档阈值。

| 缓冲区交换阈值 | 吞吐 (ops/s) | 带宽 (MB/s) | Avg (us) | P50 (us) | P99 (us) | P99.9 (us) | Max (us) |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `4 KB` | 6,533,368 | 423.69 | 0.12 | 0.03 | 0.61 | 6.73 | 2,694.73 |
| `64 KB` | 5,430,289 | 352.15 | 0.14 | 0.04 | **0.08** | **1.64** | 1,374.61 |
| `1 MB` | 7,487,423 | 485.56 | 0.09 | 0.04 | 0.10 | 3.03 | 1,269.68 |

![Flush Threshold vs Throughput & P99 Latency](bench/results/async_aof_logger_bench/exp3_batch_threshold.png)

可以看到，`4 KB` 时大约每写 60 条（1.67%）就会触发一次换缓冲和 `cv_.notify_one()`，P99 刚好踩在唤醒开销上（`0.61 us`），P99.9 达到 `6.73 us`。调到 `64 KB` 后，触发比例降到约 0.10%（每 ~963 条一次），P99 降到 **`0.08 us`**（降 7.6 倍）、P99.9 降到 **`1.64 us`**（降 4.1 倍），同时相比 `1 MB` 能把 `kill -9` 时未 `write()` 的上限控制在 64 KB 以内。综合权衡下来，`AsyncAofLogger` 默认取了 **`64 KB`**。

---

### 4. `epoll` 触发模式对比（LT vs ET）

复现命令：

```bash
cmake --preset release && cmake --build --preset release --target epoll_echo_server -j$(nproc)
python3 bench/epoll_echo_bench/bench_epoll_echo.py build/release/epoll_echo_server
```

#### 4.1 LT（每次 4 KB）vs ET（读空至 `EAGAIN`）的系统调用次数

写网络层前，我先写了一个简化的 `epoll_echo_server` 对比 LT（每次事件回调读 4 KB）和 ET（单次唤醒循环读到返回 `EAGAIN`）的差异。实验用 `strace -c -e trace=epoll_wait,epoll_pwait,read,write,accept4,epoll_ctl` 包住服务进程（传参数 `0` 和 `1` 切换模式），本地回环客户端（开启 `TCP_NODELAY`）分别发 `1 × 64 KB` 和 `10 × 64 KB` 数据并校验回显。统计结果里包含 1 次启动就绪探测连接、1 次测试连接以及日志输出带来的约 4 次 stdout/stderr `write()`。

| 测试载荷 | 触发模式 | `epoll_wait`（`errors`） | `read`（`errors`） | `write` | `accept4`（`errors`） | `epoll_ctl` | 总系统调用数 |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| `1 × 64 KB` | LT（4 KB/次） | 20（0） | 22（0） | 20 | 2（0） | 5 | 69 |
| `1 × 64 KB` | ET（抽干至 `EAGAIN`） | **5（1）** | 22（0） | 20 | 4（2） | 5 | **56** |
| `10 × 64 KB` | LT（4 KB/次） | 164（0） | 166（0） | 164 | 2（0） | 5 | 501 |
| `10 × 64 KB` | ET（抽干至 `EAGAIN`） | **9（0）** | 171（5） | 164 | 4（2） | 5 | **353** |

在 `10 × 64 KB` 下，LT 每读 4 KB 就退出回调，因为接收缓冲区里还有剩，fd 会被反复塞回就绪队列，一共触发了 **164 次 `epoll_wait`**；而 ET 一次唤醒就尽量把缓冲区读空，`epoll_wait` 降到了 **9 次（减少 94.5% / 18.2 倍）**，总系统调用从 501 次降到 353 次（减少 29.5%）。

同时 ET 的额外成本也能在 `errors` 列里直接看到：`read` 多了 `5` 次返回 `EAGAIN` 的探底调用，`accept4` 多了 `2` 次（每建一条连接多一次）。在大包突发场景下，省下来的 `epoll_wait` 远大于这几次探底开销。

#### 4.2 去掉 `strace` 后的吞吐与 RTT 延迟对比

为了看真实场景下的差距，去掉 `strace` 后，用 Python 多线程客户端（开启 `TCP_NODELAY`，预热后统计完整请求-回显 RTT）分别测了 `1 / 16` 并发 × `64 B / 64 KB` 载荷组合。由于 Python 客户端有 GIL 限制，绝对 QPS 不算极限，主要看同条件下 LT 和 ET 的相对变化趋势。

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

对比非常清晰：
- **小包场景（`1c 64B`）**：LT 跑出 `9,389 QPS`（P50 `30.44 us`），明显高于 ET（`3,321 QPS`，P50 `302.85 us`）。因为 64 B 的包 1 次 `read()` 就读完了，ET 却必须再调一次 `read()` 拿到 `EAGAIN` 才敢停下来，白白多付一次系统调用。
- **大包并发场景（`16c 64KB`）**：ET 吞吐达到 **`2,197 QPS / 137.34 MB/s`**，是 LT（`1,134 QPS / 70.90 MB/s`）的 **`1.94x`**，P99 从 `27.27 ms` 降到 **`10.93 ms`（降 59.9%）**。LT 这里慢并不是因为触发模式本身，而是 4 KB 缓冲区太小，16 条连接来回切了 16 轮 `epoll_wait`。

考虑到 KV 服务的绝大多数 RESP 请求都是几十到几百字节的小包，后面正式写 `EventLoop` 和 `Connection` 时，我采用了 Muduo 和 Redis 常用的 **LT + `readv`（搭配 64 KB 栈上临时缓冲区 `extraBuf`）** 方案：小包一次 `readv` 就返回，省掉了 ET 每包必付的 `EAGAIN`；大包单次 `readv` 也能直接吞下 64 KB 以上的数据，同时 LT 的状态机容错性更好，不容易因为漏读导致连接卡死。

---

### 5. 单请求全链路堆分配分析（`RespParser` + `CommandDispatcher`）

复现命令：

```bash
cmake --preset release && cmake --build --preset release --target dispatcher_alloc_bench -j$(nproc)
./build/release/dispatcher_alloc_bench
```

#### 5.1 单条 `SET` / `GET` 的 `operator new` 次数与字节拆解

写完协议解析和命令分发之后，我想把稳态下（复用 `args` 和预留容量的 `out_buf`，不发生哈希表 `rehash`）一条请求从进入 `RespParser::parse`、经过 `CommandDispatcher::dispatch` 到响应编码完成的每一笔堆分配都查清楚。

做法是在独立的 `release` 测试程序里替换全局 `operator new` / `operator delete`（加上 `__attribute__((noinline))` 避开 GCC 15 `-O3` 不对称内联带来的 `-Wmismatched-new-delete` 误报），用 `thread_local` 作用域计数器只统计预热后单条请求执行期间的分配次数和字节数，分别覆盖 `PING`、未知命令、SSO 短键值（`12B + 12B`）和跨 SSO 长键值（`32B + 32B`）的 `SET` 新插/覆盖与 `GET` 命中/未命中。

顺带一提，这次测试还意外帮我抓出了一个隐藏 bug：初测时发现 `SET new (32B+32B)` 触发了 6 次分配（268 B），`SET upd` 触发了 4 次（132 B），都比理论值刚好多了 **`2 × 33 B = 66 B`**。顺着调用链查下去，发现是 `ShardedLRUCache::set` 按值接收 `std::string` 后，转调 `LRUCache::set` 时忘了写 `std::move`，白白多拷贝了一份 key 和 value。补上 `std::move` 后再测，所有数字都和理论计算完全对上了：

| 请求场景 | 修复前（次数 / 字节） | 修复后（次数 / 字节） | 修复后逐字节来源拆解 |
| :--- | :---: | :---: | :--- |
| `PING` | 0 / 0 B | **0 / 0 B** | 零拷贝解析 + 零分配命令比较 + 复用 `out_buf` |
| `UNKNOWN (COMMAND DOCS)` | 0 / 0 B | **0 / 0 B** | 直接 `append` 静态 `.rodata` 错误字符串 |
| `SET new (12B+12B, SSO)` | 2 / 136 B | **2 / 136 B** | **`96 B`（`std::list<Node>`）+ `40 B`（`unordered_map` 节点，含 8B 缓存哈希）** |
| `SET upd (12B+12B, SSO)` | 0 / 0 B | **0 / 0 B** | 命中已有节点原地更新，SSO 无堆分配 |
| `GET hit (12B+12B, SSO)` | 0 / 0 B | **0 / 0 B** | `string_view` 视图键查找 + 返回短串走 SSO |
| **`SET new (32B+32B, Heap)`** | **6 / 268 B** | **4 / 202 B** | `136 B`（两容器节点）+ **`2 × 33 B`**（`32B + '\0'` 的 key/value 堆分配） |
| **`SET upd (32B+32B, Heap)`** | **4 / 132 B** | **2 / 66 B** | `deal_with_SET` 构造 `std::string(args[1])` 和 `std::string(args[2])`（`2 × 33 B`） |
| `GET hit (32B+32B, Heap)` | 1 / 33 B | **1 / 33 B** | 返回 `std::optional<std::string>` 拷贝 32B value（`33 B`） |
| `GET miss (31B key, Heap)` | 0 / 0 B | **0 / 0 B** | 全链路验证 C++17 `string_view` 查找不触发临时 key 分配 |

补齐 `std::move` 后，`SET new (32B+32B)` 从 6 次降到 **4 次（202 B，少 33%）**，`SET upd` 从 4 次降到 **2 次（66 B，少 50%）**。

这张拆解表也把后面 v2 怎么继续压低热路径分配看得很清楚：
1. **覆盖写降到 0 次分配**：如果把 `ShardedLRUCache::set` / `LRUCache::set` 改成直接接收 `std::string_view`，覆盖已有 key 时对原有 `it->value.assign(val)` 复用容量，就能把 `SET upd (32B)` 从 `2 次` 直接降到 **0 次**。
2. **长值 `GET` 消除返回值拷贝**：给 `ShardedLRUCache` 提供锁内回调接口，直接把命中的 `value` 视图写进 `out_buf`，可以省掉长值 `GET hit` 最后那 **1 次 `33 B`** 的拷贝。
3. **容器节点分配（`96 B + 40 B = 136 B`）**：占了新插入固定分配开销的一半以上，和实验 1.2（7.27x 内存放大）、实验 2.4（L2 到 RAM 衰减 8.86x）相互印证，指向对象池和侵入式链表改造。

---

### 6. 线性缓冲区与 `TCP_NODELAY` 验证（`Buffer` + `EventLoop`）

复现命令：

```bash
cmake --preset release && cmake --build --preset release --target buffer_bench mini_kv_server -j$(nproc)
taskset -c 0 ./build/release/buffer_bench
# 另起终端运行 mini_kv_server 6379 后执行：
python3 bench/buffer_bench/bench_tcp_nodelay.py 6379
timeout 5 redis-cli -p 6379 --latency
```

#### 6.1 `std::string::erase(0, n)` vs `Buffer::retrieve(n)`

如果直接拿 `std::string` 当连接读缓冲区，每解析完一条命令就调一次 `erase(0, consumed)`，每次都会触发 $O(\text{剩余长度})$ 的 `memmove`，遇到大粘包就会退化成 $O(N^2)$。而 Muduo 风格的线性 `Buffer` 维护 `read_idx_` 和 `write_idx_` 双下标：消费数据时只是 $O(1)$ 挪一下读指针，读空直接复位，只有写到尾部空间不够时才做一次 Compact。

实验用一条标准 33 B 的 RESP 命令 `*3\r\n$3\r\nSET\r\n$4\r\nkey1\r\n$4\r\nval1\r\n` 做基本单元，单核绑核（`taskset -c 0`）跑了两组对比：
- **Exp 1A（粘包批量消费）**：分别拼出 `1,000 / 5,000 / 20,000` 条粘包（`32 KB / 161 KB / 644 KB`），对比「纯消费（`drain-only`）」和「加上 `RespParser::parse` 完整消费（`parse+drain`）」；
- **Exp 1B（长连接流式半包）**：循环 `200,000` 轮「追加 8 条命令 → 消费 7 条留 1 条半包」（共 `1,400,000` 次消费），对比总耗时与单条耗时。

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

数据走势和复杂度分析基本吻合：
- 粘包条数从 1,000 扩大 20 倍到 20,000 时，`erase(0, n)` 耗时从 `0.346 ms` 涨到 `165.965 ms`（约 **480 倍**，接近 $20^2 = 400$ 的 $O(N^2)$ 增长）；而 `Buffer::retrieve(n)` 只从 `0.001 ms` 涨到 `0.012 ms`。算上完整 RESP 解析，2 万条粘包依然快了 **`216.51x`**，长连接流式半包场景下也快了 **`5.62x`**。
- 这里还顺带测出了 `RespParser` 的单核解析速度：`20,000` 条完整 `SET` 命令解析加消费一共才花 `0.729 ms`，折合吞吐 **`27.43M cmds/s`（约 `36.5 ns/cmd`）**，远高于网络系统调用和分片缓存的上限，说明协议解析不会成为瓶颈。

#### 6.2 `TCP_NODELAY` 对小包延迟的影响（Nagle 与延迟 ACK）

平时常说写网络服务要开 `TCP_NODELAY`，否则会撞上 Nagle 算法和 Linux 40 ms 延迟 ACK 的组合，导致延迟暴增。不过在纯一问一答（发一个包等一个回包）的模式里，任意时刻在途只有 1 个小包，并不会触发 Nagle 扣包；真正会触发 40 ms 死等的是连续两次小 `send()` 后再读响应（`write-write-read`）：第 2 个小包要等第 1 个包的 ACK，而接收端又在等数据捎带 ACK，一等就是 40 ms。

为了在真实服务上验证这一点，测试启动 `release` 版 `mini_kv_server`（监听 `127.0.0.1:6379`，服务端默认开启 `TCP_NODELAY`），客户端脚本分别测了两种发包方式在 `TCP_NODELAY=1` 和 `TCP_NODELAY=0` 下的 RTT：单次 `send("*1\r\n$4\r\nPING\r\n")`（2,000 次），以及拆成两次小 `send("*1\r\n")` + `send("$4\r\nPING\r\n")`（40 次），最后也用 `redis-cli -p 6379 --latency` 测了端到端延迟。

| 测试模式 | Avg (ms) | P50 (ms) | P99 (ms) | Max (ms) |
| :--- | ---: | ---: | ---: | ---: |
| `Single-send PING (NODELAY=1)` | 0.143 | 0.029 | 1.059 | 8.981 |
| `Single-send PING (NODELAY=0)` | 0.035 | 0.027 | 0.319 | 1.537 |
| `Write-Write-Read (NODELAY=1)` | **0.055** | **0.042** | **0.293** | **0.293** |
| `Write-Write-Read (NODELAY=0)` | **43.468** | **41.467** | **69.381** | **69.381** |

- `redis-cli -p 6379 --latency`（389 samples）：`min: 0 ms, max: 3 ms, avg: 0.56 ms`。

结果和预期完全一致：单包 ping-pong 下开关 `TCP_NODELAY` 的 P50 都在 `0.027–0.029 ms`，没有出现 40 ms 停顿；可只要出现连续小包写入（`Write-Write-Read`），关闭 `TCP_NODELAY` 立马撞上 40 ms 延迟 ACK，P50 从 **`0.042 ms` 跳到了 `41.467 ms`（987 倍）**，Avg 从 `0.055 ms` 跳到 `43.468 ms`（790 倍）。因此 `EventLoop::handle_accept()` 接入每个客户端连接后都会默认开启 `TCP_NODELAY`，避免服务端分片写响应或部分写恢复时触发 40 ms 尾延迟。

---

### 7. `SO_REUSEPORT` 连接分布与线程数影响（`mini_kv_server`）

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

#### 7.1 `SO_REUSEPORT` 连接分布是否均匀

用 `SO_REUSEPORT` 让内核直接把新连接分发给多个 `EventLoop` 线程，写起来很省事，也没有 `accept` 锁竞争，但内核只是按连接四元组做哈希，并不知道各个线程现在有多忙。为了看清中小连接数下分布到底偏不偏，我分别起了 2 / 4 / 8 线程的 `mini_kv_server`，用 `redis-benchmark -c 64` 压完后发 `SIGINT` 优雅退出，在退出日志里打印每个线程累计接入的 `accepted_count_`（包含 1 条启动时的 `CONFIG GET` 探测连接）。

| 服务端线程数 | 压测命令 | 总接入连接数 | 各线程连接分布 | 最小 / 最大 | 最大倾斜比（Max / Min） |
| :---: | :--- | :---: | :--- | :---: | :---: |
| 4 | `-c 64 -t get` | 65 | `12 / 13 / 24 / 16` | `12` / `24` | **2.00x**（最重超均值 +47.7%） |
| 2 | `-c 64 -t set,get` | 129 | `56 / 73` | `56` / `73` | 1.30x |
| 4 | `-c 64 -t set,get` | 129 | `31 / 34 / 32 / 32` | `31` / `34` | 1.10x |
| 8 | `-c 64 -t set,get` | 129 | `15 / 15 / 14 / 14 / 20 / 13 / 21 / 17` | `13` / `21` | **1.62x** |

样本不多的时候倾斜还是挺明显的：4 线程 65 条连接下，最忙的 Thread 2 分到了 24 条，最闲的 Thread 0 只有 12 条，差了刚好 **2.00 倍**；8 线程 129 条连接下最大最小也差了 **1.62 倍**（21 vs 13）。而且就算连接总数很大、数量上趋于均匀，内核哈希还是感知不到哪些长连接是热点连接，也没法做动态均衡。v1 为了保持架构简单先沿用 `SO_REUSEPORT`，后面 v2 打算改成主从 Reactor，在应用层按活跃连接数分发。

#### 7.2 线程数与 CPU 核数的关系（`perf stat`）

在 4 vCPU 虚拟机里，如果不断把服务端线程数从 `1` 加到 `2 / 4 / 8`（直到核数的两倍），吞吐和调度开销会怎么变化？这里用 `perf stat -e context-switches,cpu-migrations` 包住服务端，在另一个终端用默认的单线程 `redis-benchmark -p 6379 -c 64 -n 200000 -P 16 -r 10000 -t set,get -q` 跑固定 40 万次请求。

| `--threads` | SET QPS (ops/s) | SET P50 (ms) | GET QPS (ops/s) | GET P50 (ms) | `context-switches` | `cpu-migrations` | User CPU (s) | Sys CPU (s) |
| :---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **1** | **546,448** | **1.199** | **558,659** | **1.087** | **604** | **27** | 0.281 | **0.371** |
| 2 | 409,836 | 1.319 | 396,825 | 1.311 | 3,992（6.6x） | 55（2.0x） | 0.366 | 0.515 |
| 4（= 核数） | 311,526 | 1.687 | 328,947 | 1.607 | 6,743（11.2x） | 986（36.5x） | 0.401 | 0.588 |
| 8（2× 核数） | 270,636 | 1.951 | 328,407 | 1.679 | **10,048（16.6x）** | **2,167（80.3x）** | 0.409 | **0.677** |

跑完这组实验有两个挺有意思的发现：
- **单核就能跑到 55.87 万 QPS**：`--threads 1` 时，服务端 1 个线程和压测端 1 个线程各占一个核，几乎没有跨核迁移和锁争抢（`context-switches` 只有 604、`cpu-migrations` 只有 27），40 万次请求总 CPU 时间才 `0.652 s`，吞吐达到了 **`546k`（SET）/ `558k`（GET）QPS**。这也挺直观地解释了为什么 Redis 在纯内存命令场景下长期坚持单线程模型。
- **为什么同机加线程反而越跑越慢**：一方面，`redis-benchmark` 默认只用单线程发压，而且和服务端挤在同一个 4 vCPU 虚拟机里，压测端自己先顶到瓶颈；另一方面，服务端开到 2 / 4 / 8 线程后，跑同样的 40 万次请求，`context-switches` 涨了 **16.6 倍**、`cpu-migrations` 涨了 **80.3 倍**，内核态耗时增加了 **82.6%**（`0.371 s -> 0.677 s`），多线程反复抢 1 万个热键对应的分片锁，MESI 缓存行同步和核间抢占直接把吞吐拖了下来。

这个现象也帮我纠正了后面的压测方法：第 9 节做正式端到端梯度压测时，必须开启 `redis-benchmark --threads` 多线程压测端，并用 `taskset` 把服务端和压测端绑在不同的核上隔离开，才能看出多 Reactor 真正的多核扩展效果；同时服务端实际部署时，线程数也不应该超过可用物理核数。

---

### 8. 把 AOF 追加放进分片锁的端到端开销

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

#### 8.1 AOF 关闭 vs 开启（`everysec`）对比

为了保证多线程写同一个 Key 时「内存生效顺序和 AOF 日志顺序一致」，我把 `AsyncAofLogger::append()` 放进了 `ShardedLRUCache::with_lock` 分片锁里面。虽然锁内只是往用户态缓冲区做一次 `memcpy`，不会直接阻塞在磁盘 I/O 上，但写路径上毕竟多了 RESP2 日志帧序列化、获取 `aof.mtx_` 以及后台线程持续 `write()`/`fsync()` 的 CPU 消耗。

这里在同机 4 vCPU（`ext4` 真实磁盘）下，对 `1` 线程和 `4` 线程的 `mini_kv_server` 分别对比不开 AOF 和开启 `--fsync everysec`，压测 200,000 次纯写 `SET`（`-c 64 -P 16 -r 10000`）。

| 配置 | SET 吞吐 (QPS) | 相对 AOF OFF | 单请求摊销耗时 | Avg (ms) | P50 (ms) | P95 (ms) | P99 (ms) | Max (ms) |
| :--- | ---: | :---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `1T + AOF OFF` | **738,007.38** | 基准 | `1.36 us` | 1.076 | 0.743 | 2.823 | 4.167 | 8.167 |
| `1T + AOF ON (everysec)` | **412,371.12** | **-44.1%** | `2.43 us` (`+1.07 us`) | 2.323 | 2.095 | 4.375 | **5.791** | **9.159** |
| `4T + AOF OFF` | **306,748.47** | 基准 | `3.26 us` | 1.823 | 1.775 | 3.015 | 3.775 | 27.663 |
| `4T + AOF ON (everysec)` | **269,905.53** | **-12.0%** | `3.71 us` (`+0.45 us`) | 2.105 | 2.039 | 3.639 | **5.431** | **11.327** |

从数据来看：
- **单核高吞吐下，开启 AOF 平均每条请求多花约 `1.07 us`**：纯内存 `SET` 在 `-P 16` 下本来已经跑到了 `738k QPS`（每条只要 `1.36 us`），开启 AOF 后降到 `412k QPS`（`2.43 us`，-44.1%）。多出来的 `1.07 us` 主要分摊在三块：序列化约 40 B 的 RESP2 日志帧、锁内获取全局 `aof.mtx_` 并拷贝进双缓冲（含 4 字节长度头），以及后台刷盘线程以约 `18 MB/s` 持续做 `write()` 和周期 `fsync()` 占用的同机 CPU。
- **双缓冲确实隔离掉了磁盘刷盘抖动**：对照实验 3.2 测出来的单次磁盘 `fsync()`（均值 `5.52 ms`，同步 `kAlways` 只有 `202 ops/s`），开启异步双缓冲后全链路依然能跑到 **41.2 万 QPS（1T）/ 27.0 万 QPS（4T）**，P99 保持在 `5.43–5.79 ms`，Max 也只有 `9.16–11.33 ms`，没有被磁盘 I/O 卡住。
- **4 线程降幅更小（-12.0%），但也暴露了后续瓶颈**：4 线程下 RESP2 序列化分摊到了多核，单请求净增耗时降到了 `+0.45 us`。不过在核数更多、写入更饱和的场景下，32 个分片在持锁期间都要抢同一把全局 `aof.mtx_`，早晚会变成串行瓶颈。所以 v2 打算按分片或按 Reactor 线程维护独立日志缓冲，再配合递增 LSN 归并落盘或做 Group Commit。

---

## 9. 端到端压测（`redis-benchmark` 梯度与系统调用统计）

复现命令：

```bash
cmake --preset release && cmake --build --preset release --target mini_kv_server -j$(nproc)

# 1. 全量端到端梯度压测（自动预热、taskset 绑核隔离、每组连跑 3 次取中位数，输出 CSV）
bash bench/run_bench.sh
# 原始数据落盘路径：bench/results/e2e_bench/summary.csv

# 2. Pipeline 系统调用摊薄统计（单线程服务端绑核 0，压测端绑核 2，分别测 -P 1 与 -P 16）
taskset -c 0 strace -c -f ./build/release/mini_kv_server --port 16379 --threads 1
# 另开终端：
taskset -c 2 redis-benchmark -p 16379 -c 16 -n 50000 -P <1|16> -r 5000 -d 64 -t set -q
```

这一节的梯度压测统一了负载和隔离条件：压测客户端为 `redis-benchmark 8.0.5`（开启 `--threads 2`，`-c 1` 时自动退回 1 线程），Payload 设为 `-d 64`（64 字节跨过 GCC 15B 的 SSO 阈值），Key 空间取 `-r 50000`（小于服务端 `100,000` 的默认容量，排除 LRU 淘汰干扰）。每次重启切换服务端配置后先跑 50,000 次 `SET` 预热，正式测试每组连跑 3 次取中位数。

### 9.1 隔离核多 Reactor 梯度压测

#### 并发连接 × Pipeline 梯度（Matrix A）

配置：服务端 `--threads 2` 绑核 `0-1`，压测端绑核 `2-3`，纯内存模式（AOF OFF），`-d 64 -r 50000`。

| 并发 `-c` | `-P` | 操作 | QPS (ops/s) | Avg (ms) | P50 (ms) | P99 (ms) | P99.9 (ms) | Max (ms) |
| :---: | :---: | :---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 1 | SET | 1,236.19 | 0.779 | 0.783 | 1.711 | 3.055 | 10.543 |
| 1 | 1 | GET | 1,240.82 | 0.774 | 0.775 | 1.703 | 2.887 | 7.031 |
| 16 | 1 | SET | 22,099.45 | 0.491 | 0.335 | 2.159 | 3.943 | 11.607 |
| 16 | 1 | GET | 22,182.79 | 0.504 | 0.359 | 2.047 | 4.079 | 13.471 |
| 64 | 1 | SET | **36,023.05** | 1.021 | 0.879 | 3.223 | 6.183 | 14.175 |
| 64 | 1 | GET | **36,245.02** | 1.019 | 0.847 | 3.455 | 8.095 | 14.527 |
| 256 | 1 | SET | 32,959.79 | 4.239 | 3.703 | 16.671 | 24.879 | 38.143 |
| 256 | 1 | GET | 32,829.94 | 4.144 | 3.943 | 12.855 | 18.975 | 29.311 |
| 1 | 16 | SET | 17,982.38 | 0.852 | 0.847 | 1.775 | 3.007 | 5.743 |
| 1 | 16 | GET | 17,983.99 | 0.853 | 0.855 | 1.767 | 3.303 | 5.751 |
| 16 | 16 | SET | **199,401.80** | 0.962 | **0.775** | **3.111** | 4.951 | 6.047 |
| 16 | 16 | GET | **196,850.39** | 0.984 | **0.783** | **3.303** | 9.871 | 11.583 |
| 64 | 16 | SET | 264,900.66 | 3.088 | 2.775 | 8.463 | 11.535 | 12.927 |
| 64 | 16 | GET | 263,852.25 | 2.405 | 2.135 | 6.631 | 14.751 | 15.927 |
| 256 | 16 | SET | 264,200.78 | 10.482 | 10.175 | 22.751 | 27.743 | 32.095 |
| 256 | 16 | GET | **388,349.53** | 9.435 | 9.071 | 20.447 | 27.759 | 33.055 |

结果分析：
- **单连接符合利特尔法则（Little's Law）**：`-c 1 -P 1` 时单次往返 P50 是 `0.78 ms`，按理论算上限大约是 $1 / 0.00078 \approx 1,282$ QPS，实测 `1,236–1,241 QPS` 基本吻合。打开 `-P 16` 后单批往返延迟几乎没涨（`0.85 ms`），单连接吞吐直接提高到了 **`14.55x`**，比较接近 16 倍的理论值。
- **并发最佳区间与排队拐点**：不开 Pipeline（`-P 1`）时，`-c 64` 达到峰值（`36.2k QPS`，P50 `0.85 ms`），继续推到 `-c 256` 反而掉了 `-8.5%`，P50 和 P99 分别放大 `4.5x` 和 `5.2x`，说明已经进入排队拥塞区。开启 `-P 16` 后，`-c 16` 是一个很均衡的点（近 20 万 QPS，P50 保持在亚毫秒 `0.78 ms`）；拉到 `-c 256` 时写路径在 `264k` 左右饱和（受 64B 字符串堆分配和节点更新限制），而纯读 `GET` 还能继续涨到 **`388.3k QPS`**。

#### 多 Reactor 线程扩展曲线（Matrix B）

配置：固定 `-c 64 -d 64 -r 50000`（纯内存），压测端统一用 `--threads 2`。其中 `1T` 和 `2T` 做到服务端与压测端严格绑核隔离，`4T` 因为虚拟机总共只有 4 个 vCPU，所以会和压测端共享物理核，存在同机核争抢。

| 服务端线程 | 核隔离配置 | `-P` | 操作 | QPS (ops/s) | 相对 1T 加速比 | P50 (ms) | P99 (ms) | P99.9 (ms) |
| :---: | :--- | :---: | :---: | ---: | :---: | ---: | ---: | ---: |
| 1 | 核 `0` vs 核 `2-3` | 1 | SET | 24,962.56 | 1.00x | 2.151 | 6.631 | 8.999 |
| 2 | 核 `0-1` vs 核 `2-3` | 1 | SET | **36,049.03** | **1.44x** | **0.823** | **3.855** | 7.327 |
| 4 | 核 `0-3`（共享） | 1 | SET | 36,218.76 | 1.45x | 0.847 | 3.279 | 6.319 |
| 1 | 核 `0` vs 核 `2-3` | 1 | GET | 26,595.74 | 1.00x | 1.975 | 6.391 | 8.551 |
| 2 | 核 `0-1` vs 核 `2-3` | 1 | GET | **33,200.53** | **1.25x** | **0.975** | **4.415** | 7.719 |
| 4 | 核 `0-3`（共享） | 1 | GET | 36,218.76 | 1.36x | 0.815 | 3.023 | 5.807 |
| 1 | 核 `0` vs 核 `2-3` | 16 | SET | 132,890.36 | 1.00x | 6.639 | 15.831 | 19.311 |
| 2 | 核 `0-1` vs 核 `2-3` | 16 | SET | **260,756.19** | **1.96x** | **2.599** | **9.143** | 14.551 |
| 4 | 核 `0-3`（共享） | 16 | SET | **394,477.28** | **2.97x** | **1.567** | **6.615** | 8.863 |
| 1 | 核 `0` vs 核 `2-3` | 16 | GET | 159,235.66 | 1.00x | 5.223 | 12.039 | 15.719 |
| 2 | 核 `0-1` vs 核 `2-3` | 16 | GET | **390,624.97** | **2.45x** | **2.127** | **6.407** | 10.663 |
| 4 | 核 `0-3`（共享） | 16 | GET | **396,039.59** | **2.49x** | **1.263** | **5.583** | 7.911 |

结果分析：
- **排除压测端瓶颈后，多 Reactor 跑出了清晰的多核正扩展**：在严格隔离核的 `1T -> 2T` 对比里，`-P 16` 的 `SET` 达到了接近线性的 **`1.96x`** 扩展（P50 降 **60.9%**，P99 降 **42.3%**）；`GET` 甚至跑出了 **`2.45x`** 的超线性加速，原因应该是双核提供了翻倍的 L1/L2 Cache 容量，同时也把每个 Reactor 的排队深度砍了一半。
- **4 核下写密集场景还能继续往上走**：64B 跨 SSO 写操作本身计算和堆分配更重，32 分片锁在 4 线程下把 `SET` 推到了 **`394.5k QPS`**（**2.97x**，P99 从 `15.83 ms` 压低到 `6.62 ms`）。而 `4T` 的 `GET`（`396k`）和 `-P 1`（`36.2k`）基本停在平台期，主要是 2 线程压测端和 4 vCPU 本地环回协议栈已经先到上限了。
- **对比实验 7.2 的教训**：完全同一份二进制，在实验 7.2 不绑核、单线程发压时表现出来的是“加线程吞吐反降”，换了多线程压测端并做绑核隔离之后，立刻测出了 `1.96x–2.97x` 的正扩展。可见压测环境有没有隔离干净，对性能结论影响很大。

#### 绑核隔离下的 AOF 开销（Matrix C）

配置：服务端 `--threads 2` 绑核 `0-1`，压测端 `--threads 2` 绑核 `2-3`，`-c 64 -d 64 -r 50000 -t set`，对比上面 Matrix B 里的 `2T` 纯内存基准和开启 `--fsync everysec`。

| `-P` | AOF 模式 | SET QPS (ops/s) | 相对 AOF OFF | Avg (ms) | P50 (ms) | P99 (ms) | P99.9 (ms) | Max (ms) |
| :---: | :--- | ---: | :---: | ---: | ---: | ---: | ---: | ---: |
| 1 | OFF | 36,049.03 | 基准 | 1.052 | 0.823 | 3.855 | 7.327 | 12.223 |
| 1 | `everysec` | **33,068.79** | **-8.3%** | 1.085 | 0.903 | **3.719** | 13.759 | 22.367 |
| 16 | OFF | 260,756.19 | 基准 | 2.900 | 2.599 | 9.143 | 14.551 | 15.319 |
| 16 | `everysec` | **158,102.77** | **-39.4%** | 5.060 | 4.343 | 22.319 | 42.559 | 59.679 |

结果分析：
- 常规写入密度下（`-P 1`），开启 AOF 的影响很小，吞吐只降了 **`-8.3%`**，P99 是 `3.72 ms`，和纯内存的 `3.86 ms` 几乎一样。
- 到了高密度 Pipeline 写入（`-P 16`，每秒持续产生约 `16.6 MB/s` 的磁盘日志）时，问题就比较明显了：吞吐掉了 `-39.4%`，P99 涨到 `22.32 ms`，P99.9 涨到 `42.56 ms`。主要受限于两点：一是两条 Reactor 在分片锁里抢同一把全局 `aof.mtx_`；二是 `AsyncAofLogger` 后台线程继承了服务端的 `taskset -c 0-1` 亲和性，和两条 Reactor 一起抢这两个核去跑高频 `write()` 和 `fsync()`。这也印证了后面 v2 需要给后台 AOF 线程单独绑核，并拆掉全局日志锁。

### 9.2 Pipeline 为什么这么快（`strace -c` 系统调用统计）

前面 Matrix A 里，单连接开 `-P 16` 吞吐直接翻了 14.55 倍。为了直观看到系统调用到底省了多少，也顺便确认 `EventLoop::handle_read` 的批量合并回包有没有达到预期，这里用 `taskset -c 0 strace -c -f` 拉起单线程服务端，压测端绑在核 `2` 上分别用 `-P 1` 和 `-P 16` 跑 50,000 次 `SET`（`-c 16 -r 5000 -d 64`），跑完发 `SIGINT` 汇总系统调用表。

| 系统调用 | `-P 1` 调用次数（内核总耗时） | `-P 16` 调用次数（内核总耗时） | 缩减倍数 / 降幅 |
| :--- | ---: | ---: | :---: |
| `sendto`（回包发送） | `50,001` (`5.503 s`) | **`3,126`** (`0.336 s`) | **16.00x (-93.75%)** |
| `readv`（请求读取） | `50,018` (`0.992 s`) | **`3,143`** (`0.050 s`) | **15.91x (-93.72%)** |
| `epoll_wait`（事件唤醒） | `3,486` (`0.093 s`) | **`242`** (`0.027 s`) | **14.40x (-93.06%)** |
| `epoll_ctl`（事件增删改） | `36` (`0.422 ms`) | `36` (`0.952 ms`) | 0 次多余 `MOD` |
| **网络核心调用合计** | **`103,505`** (`6.587 s`) | **`6,511`** (`0.412 s`) | **15.90x (-93.71%)** |
| **平均每条请求网络 syscall** | **`2.070 次 / req`** | **`0.130 次 / req`** | **摊薄 15.90 倍** |

这组数字非常工整：
- 理论上 50,000 条请求按 16 条打包是 `50,000 / 16 = 3,125` 次。实测 `sendto` 刚好从 `50,000 + 1`（多出来的 1 次是启动时的 `CONFIG GET` 探测）降到了 `3,125 + 1 = 3,126`；`readv` 从 `50,000 + 1 + 17`（多出来的 17 次是连接断开时的 EOF）降到了 `3,125 + 1 + 17 = 3,143`。网络相关系统调用的内核总耗时也从 **`6.587 s` 降到了 `0.412 s`（整整 16.0 倍）**，刚好贴着 $1/16$ 的理论下限。
- 这说明 `handle_read()` 里「一次 `readv` 读入粘包 → `while` 循环解析并把响应统一拼进 `reply_buf_` → 最后一次 `send_or_queue` 发出」的聚合逻辑运行得很到位，确实把 16 次用户态/内核态切换和发包合并成了 1 次。而且全程 `epoll_ctl` 一直停在 36 次（`listen_fd` + `timer_fd` + 17 次建连 `ADD` + 17 次断连 `DEL`），一次多余的 `EPOLL_CTL_MOD` 都没触发，说明 `send_or_queue` 的快路径全部命中。

---

## 10. CPU 火焰图与全链路热点分析（`perf`）

复现命令：

```bash
# 1. 编译保留调试符号与帧指针的 -O2 剖析专用二进制（避免 -fomit-frame-pointer 导致断栈）
g++ -std=c++17 -O2 -g -fno-omit-frame-pointer -Wall -Wextra \
    -Iinclude src/main.cpp -lpthread -o build/release/mini_kv_server_prof

# 2. 在 KVM 虚拟机未透传硬件 PMU 条件下，采用内核高精度 cpu-clock 采样（999 Hz，绑核 0-1）
taskset -c 0-1 perf record -F 999 -e cpu-clock -g -o build/perf_set.data -- \
    ./build/release/mini_kv_server_prof --port 16379 --threads 2 --idle-timeout 0
# 另开终端在核 2-3 上预热并执行 150 万次 64B SET（-c 64 -P 16 -r 50000 -d 64）：
taskset -c 2-3 redis-benchmark -p 16379 --threads 2 -c 64 -n 1500000 -P 16 -r 50000 -d 64 -t set -q

# 3. 生成可交互 SVG 火焰图与用户态函数热点表
perf script -i build/perf_set.data \
    | /tmp/FlameGraph/stackcollapse-perf.pl \
    | /tmp/FlameGraph/flamegraph.pl --title "mini-kv-server CPU FlameGraph (-O2, 2T, -c 64 -P 16, 64B SET)" \
    > bench/results/e2e_bench/flamegraph_set.svg
perf report -i build/perf_set.data --stdio -g none --percent-limit 0.3 | grep -v '\[unknown\]' | head -n 45
```

> **说明**：因为 KVM 虚拟机没有透传硬件 vPMU（`cycles` / `instructions` / `cache-misses` 都不可用），而且 Ubuntu 默认的 `kernel.kptr_restrict=1` 限制非 root 进程解析内核符号表，所以这里用内核软件时钟事件 `cpu-clock` 采样（共采到 **6,873 个有效样本，0 丢样**）。所有用户态函数和 libc 系统调用边界（`send` / `readv` / `futex_wait` / `__lll_lock_wake`）都完整解析了出来。

### 10.1 全链路 CPU 热点拆解（`2T`，`-c 64 -P 16 -d 64 SET`）

![CPU FlameGraph](bench/results/e2e_bench/flamegraph_set.svg)

| 顶层模块 | 核心符号路径 | CPU 占比 (Children) | Self 热点与原因分析 |
| :--- | :--- | :---: | :--- |
| **网络回包发送** | `Connection::send_or_queue` → `libc::send` | **48.22%** | 整机最大开销；将近一半 CPU 花在 Linux 内核 TCP 发送协议栈和环回交付上 |
| **写命令与存储引擎** | `CommandDispatcher::deal_with_SET` | **39.33%** | 业务热路径总开销，主要拆成下面 4 块： |
| 　├─ 哈希索引查找 | `LRUCache::set` → `unordered_map::find` → `_M_find_before_node` | **14.66%** | 光是 `_M_find_before_node` 自己就占了 **11.69% Self CPU**，离散链式哈希节点的指针跳转和 Cache Miss 非常明显 |
| 　├─ 临时串分配与锁唤醒 | `deal_with_SET` 构造/析构 64B `std::string`、`__GI___lll_lock_wake` | **~11.91%** | `deal_with_SET (39.33%) - ShardedLRUCache::set (27.42%)`；64B 值超过 15B SSO 阈值，反复触发 `malloc`/`free` 以及解锁时的 `futex` 唤醒（`__lll_lock_wake` 占 `10.62%`） |
| 　├─ 分片锁竞争 | `ShardedLRUCache::set` → `std::mutex::lock` → `futex_wait` | **5.97%** | 2 核高并发写 5 万热键时，真正的锁等待（`futex_wait` `5.56%`）不到 6%，说明 32 分片锁隔离效果不错 |
| 　└─ LRU 链表维护 | `LRUCache::set` 自身（`4.34%`）+ `std::list::splice`（`3.00%`） | **~6.79%** | 调整双向链表头节点和更新过期时间戳 |
| **网络请求读取** | `Buffer::read_fd` → `libc::__GI___readv` | **4.98%** | `readv` 配 64 KB 栈上临时缓冲一次就能吞完 Pipeline 粘包，读路径开销只有发包的约 1/10 |
| **RESP2 协议解析** | `RespParser::parse` | **2.33%** | Self 只有 **0.95%**，和实验 6.1 测出的单核 2,740 万 cmds/s 吻合，解析器完全不是瓶颈 |
| **`EventLoop` 调度框架** | `EventLoop::run` 自身 + `epoll_wait` | **~1.35%** | `EventLoop::run (99.62%) - handle_read (98.27%)`，事件循环框架本身开销极低 |

### 10.2 从火焰图看 v2.0 的优化优先级

结合前面所有微基准、端到端压测和这份火焰图，后续 v2.0 的优化方向其实挺明确的，大致可以分成三类：

1. **最值得先做（业务热路径上约 26% 的 CPU 开销）**：
   - 把覆盖已有 Key 的 `SET` 改成接口层直接接收 `std::string_view`，对原来的 value 做 **`existing_val.assign(sv)` 原地覆写**，绕开构造临时 64B `std::string` 带来的频繁 `malloc`/`free` 和分配器锁争抢（对应约 `11.9%` 的热点）；
   - 用 **定长对象池 + 侵入式双向链表 + 开放寻址扁平哈希表** 替换 `std::list` 和 `std::unordered_map`，一口气解决实验 1.2 的 `7.27x` 内存放大、实验 2.4 的 `8.86x` L2→RAM 局部性衰减，以及火焰图里 `_M_find_before_node` 独占 `11.69%` Self CPU 的问题。
2. **其次是扩展性与持久化瓶颈**：
   - 把 v1 的 `SO_REUSEPORT` 改为主从 Reactor，解决小连接数下 `2.00x` 的静态连接分布倾斜；
   - 把 `AsyncAofLogger` 改成按分片或按线程独立的无锁日志缓冲，配合单调递增 LSN 归并落盘，并让后台刷盘线程独立绑核，再补上 `[Magic][Version][Len][Payload][CRC32]` 帧校验和后台 `BGREWRITEAOF` 重写。
3. **暂时没必要折腾的部分**：
   - `RespParser::parse`（`2.33%`）、`Buffer::read_fd`（`4.98%`）和 `EventLoop` 框架（`1.35%`）加起来都不到 `9%`，继续抠代码收益很有限；至于占了 `48.22%` 的 `send`，属于 POSIX Socket 模型下内核 TCP 协议栈的固有开销，真要再往下压就得考虑 `io_uring` 批量提交或者用户态协议栈了。
