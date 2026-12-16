# mini-kv-server

[![CI (ASan & TSan)](https://github.com/PinK-DeMON/mini-kv-server/actions/workflows/ci.yml/badge.svg)](https://github.com/PinK-DeMON/mini-kv-server/actions/workflows/ci.yml)

一个基于 **C++17** 和 Linux 系统编程从零实现的内存 KV 缓存服务（当前版本：`v1.0`）。服务端实现了 Redis **RESP2** 协议的常用子集，可以直接用 `redis-cli` 连接交互，也支持用 `redis-benchmark` 压测。

整体按模块拆分实现，包含 $O(1)$ LRU 淘汰与 TTL 过期管理、64 字节缓存行对齐的 32 分片并发缓存、独立后台双缓冲异步 AOF 持久化，以及基于 `epoll` + `SO_REUSEPORT` 的多 Reactor 网络模型。

---

## 系统架构

```mermaid
flowchart LR
    C["Clients (redis-cli / redis-benchmark)"] --> N

    subgraph Network["网络层 (SO_REUSEPORT Multi-Reactor)"]
        N["N x EventLoop (epoll + timerfd)<br/>Connection 线性 Buffer + 增量零拷贝 RESP2 解析"]
    end

    N --> D["CommandDispatcher<br/>SET / GET / DEL / EXPIRE / PEXPIREAT / TTL / PING"]
    D -->|"with_lock(key, fn)"| S

    subgraph Storage["并发存储层 (ShardedLRUCache)"]
        S["32 x alignas(64) Shard<br/>独立 std::mutex + O(1) LRUCache"]
    end

    S -.->|"持分片锁期间内存 append()"| A

    subgraph Persist["异步持久化 (AsyncAofLogger)"]
        A["双缓冲切换 (current / next)<br/>后台线程批量 write() + 按策略 fsync()"] --> Disk["AOF 文件 (4B 帧头 + 尾部截断恢复)"]
    end
```

请求链路上的几个主要设计点：

- **单连接绑定单线程**：新连接由内核通过 `SO_REUSEPORT` 分配给固定的 Reactor 线程，从建连到断开的读写和协议解析都在同一线程内完成，不需要跨线程回写响应，Pipeline 的响应顺序也自然得到保证。
- **内存与日志顺序一致**：写命令通过 `ShardedLRUCache::with_lock` 在持有分片锁期间同时完成内存更新和用户态 AOF 缓冲追加（锁内只做内存 `memcpy`），避免多线程写同一个 Key 时出现内存生效顺序和日志顺序倒置。其中 `SET` 按 WAL 顺序先写进缓冲再改内存。
- **重启恢复与异常处理**：开启持久化时，服务启动会先执行 `aof->recover()` 重放历史日志（重放时把 AOF 回调置空，防止日志翻倍），恢复完成后再开始监听端口。运行期间如果后台刷盘线程遇到 I/O 异常，会通过 `std::exception_ptr` 配合 `acquire/release` 原子状态记录故障，后续写请求直接返回 `-ERR`（避免静默丢数据），读请求依然可用。收到 `SIGINT`/`SIGTERM` 后，主线程依次停掉所有 `EventLoop`、等待工作线程退出，最后调用 `aof->stop()` 将缓冲区里剩余的日志刷盘。

---

## 功能特性（v1.0）

- **基础组件**
  - `FdGuard`：用 RAII 封装 POSIX 文件描述符，禁止拷贝、支持 `noexcept` 移动，避免异常或早退路径漏关 fd
  - `BlockingQueue<T>`：线程安全的有界阻塞队列，支持 move-only 类型和优雅停机唤醒
- **内存存储引擎**
  - `LRUCache`：结合 `std::list::splice` 和 `std::unordered_map<std::string_view, ListIter>` 实现 $O(1)$ 访问与淘汰。key 由链表节点独占，哈希表只存视图，既省了一份 key 的存储，也规避了 C++17 缺少透明哈希导致的查询期临时 `std::string` 分配。TTL 同时维护运行期 `steady_clock`（防系统时间回拨）和持久化用的绝对 Unix 毫秒，并配合惰性删除与反向采样清理
  - `ShardedLRUCache`：拆分为 32 个 `alignas(64)` 对齐的独立分片（2 的幂位运算路由、原子轮询采样清理），对外提供 `with_lock(key, fn)` 在持锁期间执行回调，并通过编译期约束防止内部容器引用逃逸出锁作用域
- **异步 AOF 持久化**
  - `AsyncAofLogger`：参考 Muduo 的双缓冲思路，前台仅负责内存追加，由独立后台线程批量 `write()` 并按策略执行 `fsync()`，支持 `kAlways` / `kEverySec` / `kNo` 三种模式
  - **崩溃恢复与错误保护**：相对过期命令（`SET ... EX/PX`、`EXPIRE`）写入日志前统一转成 `PXAT` / `PEXPIREAT` 绝对 Unix 毫秒；每条日志带 4 字节长度头，重启遇到写到一半的残缺尾部时用 `ftruncate` 自动截断；后台刷盘失败后拒绝新写入并向上层传播错误
- **协议解析与网络层**
  - `RespParser`：无状态的增量式 RESP2 解析器，二进制安全，直接切片输出 `std::string_view` 参数，能够正确处理半包、粘包并拦截畸形协议帧
  - `CommandDispatcher`：支持 `SET [EX|PX|PXAT]`、`GET`、多 Key `DEL`、`EXPIRE`、`PEXPIREAT`、`TTL`、`PING`；遇到未支持的命令（如客户端建连时发的 `COMMAND DOCS`、`CONFIG GET`）返回 `-ERR unknown command` 并保持长连接
  - `Buffer` / `Connection` / `EventLoop`：双下标线性缓冲搭配 `readv`（64 KB 栈上临时缓冲）；发送使用 `send(MSG_NOSIGNAL)`，写不完时按需注册 `EPOLLOUT`、发完即注销；限制单连接待发队列上限防止慢连接撑爆内存；建连后默认开启 `TCP_NODELAY`；借助 `timerfd` 做空闲连接超时清理与定时 TTL 采样，并支持 `SIGINT`/`SIGTERM` 优雅退出
- **测试、压测与 CI**
  - `CMakePresets.json` 提供了 `debug-asan`、`debug-tsan` 和 `release` 三套构建配置，已接入 GitHub Actions，每次提交自动跑 ASan/UBSan 和 TSan 测试
  - 配套编写了 `SIGKILL` 崩溃恢复与尾部截断校验脚本（`tests/crash_recovery_test.py`）、带核隔离的一键梯度压测脚本（`bench/run_bench.sh`），并用 `perf` 采集了 CPU 火焰图分析热点

---

## 快速开始

### 环境要求

Linux 环境，CMake >= 3.20，支持 C++17 的 GCC 或 Clang，构建工具使用 Make 或 Ninja 均可。GoogleTest 会由 CMake `FetchContent` 自动拉取。

### 编译与测试

```bash
# 1. Release 构建
cmake --preset release
cmake --build --preset release -j$(nproc)

# 2. ASan / UBSan 构建并跑全量单元测试（排查内存越界、UAF 和泄漏）
cmake --preset debug-asan
cmake --build --preset debug-asan -j$(nproc)
ctest --preset debug-asan --output-on-failure

# 3. TSan 构建并跑全量单元测试（排查多线程数据竞争和死锁）
cmake --preset debug-tsan
cmake --build --preset debug-tsan -j$(nproc)
ctest --preset debug-tsan --output-on-failure

# 4. 跑 SIGKILL 崩溃恢复与残缺尾部截断测试
python3 tests/crash_recovery_test.py --binary ./build/release/mini_kv_server --threads 4
```

### 启动服务

```bash
# 纯内存多 Reactor 模式（2 线程监听 6379 端口）
./build/release/mini_kv_server --port 6379 --threads 2

# 开启异步双缓冲 AOF 持久化（默认 everysec 策略，启动时自动重放恢复）
./build/release/mini_kv_server --port 6379 --threads 2 --aof ./build/mini_kv.aof --fsync everysec
```

### 命令行参数

| 参数 | 默认值 | 说明 |
| :--- | :--- | :--- |
| `--port <1..65535>` | `6379` | TCP 监听端口 |
| `--threads <1..64>` | `1` | `SO_REUSEPORT` Reactor 工作线程数（建议不超过物理核数） |
| `--idle-timeout <sec>` | `60` | 客户端空闲连接超时秒数，`0` 表示关闭超时清理 |
| `--aof <path>` | 关闭 | AOF 文件路径，传入后开启持久化与启动重放 |
| `--fsync <policy>` | `everysec` | 刷盘策略，支持 `always` / `everysec` / `no` |

### 客户端联调与一键压测

```bash
# 用标准 redis-cli 验证基本命令
redis-cli -p 6379 PING
redis-cli -p 6379 SET user:1 alice EX 60
redis-cli -p 6379 GET user:1
redis-cli -p 6379 TTL user:1

# 运行一键核隔离端到端梯度压测（每组跑 3 次取中位数，结果写入 bench/results/e2e_bench/summary.csv）
bash bench/run_bench.sh
```

---

## 性能测试与火焰图摘要

以下数据均在 **AMD Ryzen 7 H 255（4 vCPU KVM 虚拟机 / Ubuntu Linux / `g++ 15.2.0` / CMake `release` `-O2`）** 下的 `ext4` 真实磁盘环境中测得，完整的实验步骤、详细数据表和图表见 [BENCHMARK.md](BENCHMARK.md)。

| 模块 / 场景 | 测试内容 | 主要实测结果 | 结论与思考 |
| :--- | :--- | :--- | :--- |
| `LRUCache` | 视图键查找堆分配 | 10 万次 40B 长键查询：`std::string` 键触发 100,000 次 `malloc`，`string_view` 视图键为 **0 次** | `list` 持有 key、哈希表只存 `string_view`，避开 C++17 不支持透明哈希带来的临时分配 |
| `ShardedLRUCache` | 1 分片 vs 32 分片 | 8 线程（80% `get` / 20% `set`）：0.67M vs **2.78M QPS（4.15x）**，自愿上下文切换减少 **92.6%** | 放弃全局锁和读写锁，改用 32 分片独立 LRU 并做 `alignas(64)` 对齐 |
| `AsyncAofLogger` | 同步 vs 异步双缓冲 AOF | `ext4` 磁盘下：`kAlways` 仅 202 ops/s（P99 `7.65 ms`），`kEverySec` 单线程 `append()` 达 **752 万 ops/s（P99 `0.08 us`）** | 把磁盘写入剥离到后台线程批量刷盘，交换阈值默认取 64 KB |
| 端到端梯度压测 | 核隔离多 Reactor 扩展 | 64B Payload，`-c 64 -P 16`：`1T -> 2T -> 4T` 的 SET 为 **132.9k -> 260.8k (1.96x) -> 394.5k QPS (2.97x)**，GET 为 **159.2k -> 390.6k (2.45x) -> 396.0k QPS** | 排除单核压测端瓶颈后能看到明显的多核正扩展，2 核相比单核 P50 延迟下降约 60% |
| 端到端 AOF 开销 | 核隔离下 AOF 开关对比 | 2 核隔离 `-c 64` 64B SET：`-P 1` 时 `36.0k -> 33.1k QPS`（**-8.3%**，P99 `3.72 ms`）；`-P 16` 时 `260.8k -> 158.1k QPS`（-39.4%） | 常规写入下开销不大；高密度 Pipeline（~16.6 MB/s）下受限于全局 `aof.mtx_` 和后台线程争核 |
| `strace -c` 统计 | Pipeline 系统调用摊薄 | 50,000 次 64B SET（`-P 1` vs `-P 16`）：`sendto` 从 `50,001` 降到 **`3,126`（16.00x）**，`readv` 从 `50,018` 降到 **`3,143`（15.91x）**，平均网络 syscall 从 `2.07` 降到 **`0.13`（-93.7%）** | 验证了 `handle_read` 批量合并回包的效果，且全程没有多余的 `EPOLL_CTL_MOD` |
| `perf` CPU 火焰图 | 全链路热点分布 | `2T -c 64 -P 16` 64B SET（6,873 样本，0 丢样）：`send` 占 **48.22%**、`deal_with_SET` 占 **39.33%**（其中哈希查找 `14.66%`、临时串分配与锁唤醒约 `11.9%`、分片锁 `5.97%`、`list::splice` `3.00%`）、`readv` 占 **4.98%**、`RespParser` 占 **2.33%** | 协议解析和读路径开销已经很小，业务侧主要瓶颈在哈希节点跳转和 64B 临时串的频繁分配 |

---

## 仓库目录结构

```text
mini-kv-server/
├── .github/workflows/ci.yml        # GitHub Actions CI（debug-asan + debug-tsan）
├── include/                        # 核心模块头文件
│   ├── fd_guard.hpp                # POSIX fd 的 RAII 封装
│   ├── blocking_queue.hpp          # 有界阻塞队列（支持 move-only 与优雅停机）
│   ├── lru_cache.hpp               # O(1) LRU 淘汰 + 双时钟 TTL + 视图键零拷贝查找
│   ├── sharded_lru_cache.hpp       # 32 分片 alignas(64) 并发缓存与 with_lock 接口
│   ├── async_aof_logger.hpp        # 后台双缓冲异步 AOF、尾部截断恢复与错误传播
│   ├── resp_parser.hpp             # 无状态增量零拷贝 RESP2 解析器
│   ├── command_dispatcher.hpp      # RESP2 命令处理、过期时间改写与 AOF 追加协调
│   ├── buffer.hpp                  # 双下标线性缓冲与 readv 64 KB 栈上临时缓冲
│   ├── connection.hpp              # 连接状态封装（FdGuard + 读写缓冲 + EPOLLOUT 切换）
│   └── event_loop.hpp              # 单线程 epoll + timerfd Reactor 事件循环
├── src/
│   └── main.cpp                    # 参数解析、启动 AOF 重放、多 Reactor 启动与信号退出
├── tests/                          # GoogleTest 单元/并发测试与 SIGKILL 崩溃恢复脚本
├── bench/                          # 各模块微基准、run_bench.sh 压测脚本与 results/ 图表
├── examples/                       # 基础 Socket 及 epoll LT / ET 对比示例
├── CMakeLists.txt
├── CMakePresets.json
├── BENCHMARK.md                    # 性能测试与底层原理实验报告（含火焰图）
└── README.md
```

---

## 设计上的几个取舍

- **为什么 LRU 不用 `std::shared_mutex` 读写锁**：`get()` 命中后需要调用 `std::list::splice` 把节点挪到表头，遇到过期键时还要惰性删除，本质上都要修改容器状态。上读写锁的话几乎所有操作还是得加写锁，相当于退化成全局互斥锁，反而多了一层读写锁自身的开销。
- **为什么 v1 选 `SO_REUSEPORT` 多 Reactor，而不是“单 Reactor + 线程池”**：内存 KV 的单条命令执行只需要几百纳秒，如果扔进任务队列给线程池处理再回写，跨线程调度、唤醒以及保证响应顺序的锁开销很容易超过命令本身，单 Reactor 线程也会先卡在 `epoll` 和收发包上。采用多 Reactor 后，每条连接固定归一个线程处理，既自然保证了 Pipeline 顺序，也能直接发挥 32 分片锁的并发能力。
- **为什么 `aof_->append()` 要放进 `with_lock` 分片锁里**：如果改完内存就放锁、再在锁外写 AOF，多线程并发写同一个 Key 时就可能出现“内存里先 A 后 B，日志里先 B 后 A”，重启恢复出来的结果会和停机前相反。把 RESP2 序列化放到锁外，进锁后只做一次内存 `memcpy` 写进双缓冲，既能保证单键写序一致，又尽量不拉长临界区。
- **为什么网络层选 LT + `readv`（配 64 KB 栈上临时缓冲）**：对比实验显示，64 B 这类小包场景下，ET 模式每次读空都必须多做一次返回 `EAGAIN` 的 `read()`；而固定 4 KB 缓冲的 LT 遇到 64 KB 大包又会反复触发 `epoll_wait`。用 LT 配合两段 `readv` 和 64 KB 栈上缓冲（类似 Muduo 的做法），小包一次读完且没有多余的 `EAGAIN`，大包也能尽量一次吞下，状态机写起来还更稳妥。
- **关于淘汰与一致性语义的两个取舍**：
  - **分片局部 LRU**：32 个分片各自维护自己的 LRU 链表和容量上限，属于近似全局 LRU，是用严格全局淘汰换取多核并发吞吐（和 RocksDB `ShardedLRUCache` 的思路一致）。
  - **多 Key `DEL` 不保证跨分片原子性**：单 Key 写操作是线性一致的，多 Key `DEL` 则是按分片依次加锁删除，没有同时持多把分片锁，避免拉长临界区和引入复杂的死锁处理（类似 Redis Cluster 多槽命令的限制）。

---

## 后续优化计划（v2.0）

结合压测数据和火焰图里看到的几个主要热点，后面 v2.0 打算重点改两部分：

- **减少写路径分配并改善缓存局部性**：已有 Key 的 `SET` 更新改为接口层直接接收 `std::string_view`，对原有 `std::string` 做原地 `assign()` 覆写；进一步用定长对象池 + 侵入式双向链表 + 开放寻址扁平哈希表替换当前的 `std::list` 和 `std::unordered_map`，解决火焰图中 `_M_find_before_node`（11.69% Self CPU）和 64B 临时串分配（约 11.9%）这两个主要业务热点。
- **改进多核扩展与持久化**：将 `SO_REUSEPORT` 升级为主从 Reactor，解决小连接数下 2 倍左右的连接倾斜问题；把 `AsyncAofLogger` 改成按分片或按线程独立的日志缓冲，配合递增 LSN 归并落盘，同时把后台刷盘线程独立绑核，并补上 `[Magic][Version][Len][Payload][CRC32]` 帧校验与后台 `BGREWRITEAOF` 重写。
