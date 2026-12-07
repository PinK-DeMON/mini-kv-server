#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "lru_cache.hpp"
#include "sharded_lru_cache.hpp"

namespace {

using Clock = std::chrono::steady_clock;

// 极轻量线程本地 PRNG（无锁、零开销，避免全局 rand() 锁竞争污染测试）
inline std::uint64_t xorshift64(std::uint64_t& state) noexcept {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return state;
}

inline std::uint64_t make_seed(std::size_t thread_idx) noexcept {
    return 0x9e3779b97f4a7c15ULL ^ ((thread_idx + 1) * 0xbf58476d1ce4e5b9ULL);
}

// 预生成固定格式 Key/Value 池，确保压测热路径零 std::to_string 堆分配干扰
std::vector<std::string> make_keys(std::size_t count) {
    std::vector<std::string> keys;
    keys.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "key_%08zu", i);  // 12B (SSO)
        keys.emplace_back(buf);
    }
    return keys;
}

std::vector<std::string> make_values(std::size_t count) {
    std::vector<std::string> vals;
    vals.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "val_%012zu", i);  // 16B
        vals.emplace_back(buf);
    }
    return vals;
}

struct RunResult {
    double elapsed_sec = 0.0;
    double qps = 0.0;
    double ns_per_op = 0.0;
    std::uint64_t hits = 0;
};

// 通用多线程压测核心：固定总操作数，80% get / 20% set（或由 read_pct 指定）
RunResult run_sharded_workload(std::size_t shard_count,
                               std::size_t num_threads,
                               std::size_t key_space,
                               std::size_t total_ops,
                               std::size_t read_pct) {
    // 预留 ~30% 空间余量，避免局部哈希波动引发的容量淘汰影响读写命中率
    const std::size_t capacity = (key_space * 13) / 10 + shard_count;
    ShardedLRUCache cache(capacity, shard_count);

    const auto keys = make_keys(key_space);
    const auto vals = make_values(key_space);

    // 预热：填充全量工作集
    for (std::size_t i = 0; i < key_space; ++i) {
        cache.set(keys[i], vals[i]);
    }

    const std::size_t ops_per_thread = total_ops / num_threads;
    std::atomic<std::size_t> ready_count{0};
    std::atomic<bool> start_flag{false};
    std::atomic<std::uint64_t> total_hits{0};

    std::vector<std::thread> workers;
    workers.reserve(num_threads);

    for (std::size_t t = 0; t < num_threads; ++t) {
        workers.emplace_back([&, t]() {
            std::uint64_t rng = make_seed(t);
            std::uint64_t local_hits = 0;

            ready_count.fetch_add(1, std::memory_order_release);
            while (!start_flag.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }

            for (std::size_t i = 0; i < ops_per_thread; ++i) {
                const std::uint64_t r = xorshift64(rng);
                const std::size_t idx = static_cast<std::size_t>(r % key_space);
                const std::size_t op_roll = static_cast<std::size_t>((r >> 32) % 100);
                if (op_roll < read_pct) {
                    auto res = cache.get(keys[idx]);
                    if (res.has_value()) {
                        ++local_hits;
                    }
                } else {
                    cache.set(keys[idx], vals[idx]);
                }
            }

            total_hits.fetch_add(local_hits, std::memory_order_relaxed);
        });
    }

    while (ready_count.load(std::memory_order_acquire) < num_threads) {
        std::this_thread::yield();
    }

    const auto t0 = Clock::now();
    start_flag.store(true, std::memory_order_release);

    for (auto& th : workers) {
        th.join();
    }
    const auto t1 = Clock::now();

    const std::size_t actual_ops = ops_per_thread * num_threads;
    const double sec = std::chrono::duration<double>(t1 - t0).count();

    RunResult res;
    res.elapsed_sec = sec;
    res.qps = static_cast<double>(actual_ops) / sec;
    res.ns_per_op = (sec * 1e9) / static_cast<double>(actual_ops);
    res.hits = total_hits.load(std::memory_order_relaxed);
    return res;
}

// ============================================================================
// Exp 1: 1 分片 vs 32 分片多线程扩展曲线 (1 / 2 / 4 / 8 线程, 80% get / 20% set)
// ============================================================================
void run_exp1_scaling() {
    constexpr std::size_t kKeySpace = 100000;
    constexpr std::size_t kTotalOps = 4000000;
    constexpr std::size_t kReadPct = 80;
    const std::vector<std::size_t> thread_counts = {1, 2, 4, 8};

    std::cout << "\n[Exp 1: 1-Shard vs 32-Shard Scaling (keys=" << kKeySpace
              << ", ops=" << kTotalOps << ", 80% get / 20% set)]\n";
    std::cout << std::left << std::setw(10) << "Threads"
              << std::right << std::setw(16) << "1-Shard QPS"
              << std::setw(16) << "32-Shard QPS"
              << std::setw(12) << "32x/1x"
              << std::setw(14) << "1-Shard(s)"
              << std::setw(14) << "32-Shard(s)" << "\n";
    std::cout << std::string(82, '-') << "\n";

    std::vector<std::string> csv_lines;
    csv_lines.push_back("threads,qps_1shard,qps_32shard,ratio_32_to_1,sec_1shard,sec_32shard");

    for (std::size_t th : thread_counts) {
        const auto r1 = run_sharded_workload(1, th, kKeySpace, kTotalOps, kReadPct);
        const auto r32 = run_sharded_workload(32, th, kKeySpace, kTotalOps, kReadPct);
        const double ratio = r32.qps / r1.qps;

        std::cout << std::left << std::setw(10) << th
                  << std::right << std::fixed << std::setprecision(0)
                  << std::setw(16) << r1.qps
                  << std::setw(16) << r32.qps
                  << std::setprecision(2) << std::setw(11) << ratio << "x"
                  << std::setprecision(3)
                  << std::setw(14) << r1.elapsed_sec
                  << std::setw(14) << r32.elapsed_sec << "\n";

        char line[128];
        std::snprintf(line, sizeof(line), "%zu,%.2f,%.2f,%.3f,%.4f,%.4f",
                      th, r1.qps, r32.qps, ratio, r1.elapsed_sec, r32.elapsed_sec);
        csv_lines.emplace_back(line);
    }

    std::cout << "\n[Exp 1 CSV]\n";
    for (const auto& l : csv_lines) {
        std::cout << l << "\n";
    }
}

// ============================================================================
// Exp 2: 伪共享 (False Sharing) 双层对照实验
//   2a: 纯净锁+计数器（8线程各自只锁独立槽位，逻辑竞争=0，纯放大缓存行乒乓）
//   2b: 严格连续排列的真实 LRUCache 分片（无对齐 vs alignas(64)）
// ============================================================================
struct UnalignedSlot {
    std::mutex mutex;
    std::uint64_t counter = 0;
};

struct alignas(64) AlignedSlot {
    std::mutex mutex;
    std::uint64_t counter = 0;
};

template <typename SlotT>
void run_false_sharing_counter(const char* label,
                               std::size_t num_threads,
                               std::size_t ops_per_thread) {
    // 严格连续数组，确保相邻 Slot 物理紧邻
    auto slots = std::make_unique<SlotT[]>(num_threads);

    const auto addr0 = reinterpret_cast<std::uintptr_t>(&slots[0]);
    const auto addr1 = reinterpret_cast<std::uintptr_t>(&slots[1]);
    const bool shares_line = ((addr0 >> 6) == (addr1 >> 6)) ||
                             (((addr0 + sizeof(SlotT) - 1) >> 6) == (addr1 >> 6));

    std::atomic<std::size_t> ready{0};
    std::atomic<bool> go{false};
    std::vector<std::thread> workers;
    workers.reserve(num_threads);

    for (std::size_t t = 0; t < num_threads; ++t) {
        workers.emplace_back([&, t]() {
            ready.fetch_add(1, std::memory_order_release);
            while (!go.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (std::size_t i = 0; i < ops_per_thread; ++i) {
                std::lock_guard<std::mutex> lock(slots[t].mutex);
                slots[t].counter += 1;
            }
        });
    }

    while (ready.load(std::memory_order_acquire) < num_threads) {
        std::this_thread::yield();
    }
    const auto t0 = Clock::now();
    go.store(true, std::memory_order_release);
    for (auto& th : workers) {
        th.join();
    }
    const auto t1 = Clock::now();

    std::uint64_t checksum = 0;
    for (std::size_t t = 0; t < num_threads; ++t) {
        checksum += slots[t].counter;
    }

    const double sec = std::chrono::duration<double>(t1 - t0).count();
    const double total_ops = static_cast<double>(num_threads) * static_cast<double>(ops_per_thread);
    const double qps = total_ops / sec;

    std::cout << "[Exp 2a: False Sharing Counter | " << label << "]\n"
              << "  sizeof(Slot)   : " << sizeof(SlotT) << " B, alignof=" << alignof(SlotT) << " B\n"
              << "  &s[1] - &s[0]  : " << (addr1 - addr0) << " B (cross/share 64B line: "
              << (shares_line ? "YES" : "NO") << ")\n"
              << "  Elapsed        : " << std::fixed << std::setprecision(4) << sec << " s\n"
              << "  Total QPS      : " << std::setprecision(0) << qps << " ops/s"
              << " (checksum=" << checksum << ")\n";
}

// 严格物理连续的不可移动 Shard 容器（绕过 malloc chunk 间隔与 deque 512B 分块干扰）
template <typename ShardT>
class ContiguousShardArray {
public:
    ContiguousShardArray(std::size_t count, std::size_t per_shard_cap) : count_(count) {
        void* raw = ::operator new(sizeof(ShardT) * count_, std::align_val_t{alignof(ShardT)});
        data_ = static_cast<ShardT*>(raw);
        std::size_t constructed = 0;
        try {
            for (; constructed < count_; ++constructed) {
                new (&data_[constructed]) ShardT(per_shard_cap);
            }
        } catch (...) {
            for (std::size_t j = constructed; j > 0; --j) {
                data_[j - 1].~ShardT();
            }
            ::operator delete(data_, std::align_val_t{alignof(ShardT)});
            throw;
        }
    }

    ~ContiguousShardArray() {
        for (std::size_t i = count_; i > 0; --i) {
            data_[i - 1].~ShardT();
        }
        ::operator delete(data_, std::align_val_t{alignof(ShardT)});
    }

    ContiguousShardArray(const ContiguousShardArray&) = delete;
    ContiguousShardArray& operator=(const ContiguousShardArray&) = delete;

    ShardT& operator[](std::size_t i) noexcept { return data_[i]; }

private:
    std::size_t count_ = 0;
    ShardT* data_ = nullptr;
};

struct UnalignedCacheShard {
    std::mutex mutex;
    LRUCache cache;
    explicit UnalignedCacheShard(std::size_t cap) : cache(cap) {}
};

struct alignas(64) AlignedCacheShard {
    std::mutex mutex;
    LRUCache cache;
    explicit AlignedCacheShard(std::size_t cap) : cache(cap) {}
};

template <typename ShardT>
void run_false_sharing_cache(const char* label,
                             std::size_t num_threads,
                             std::size_t ops_per_thread) {
    constexpr std::size_t kShardCount = 32;
    constexpr std::size_t kKeysPerShard = 128;  // 极热小工作集，尽量暴露外层分片元数据/锁伪共享

    ContiguousShardArray<ShardT> shards(kShardCount, kKeysPerShard * 2);

    const auto addr0 = reinterpret_cast<std::uintptr_t>(&shards[0]);
    const auto addr1 = reinterpret_cast<std::uintptr_t>(&shards[1]);
    const bool shares_line = ((addr0 + sizeof(ShardT) - 1) >> 6) == (addr1 >> 6);

    const auto keys = make_keys(kKeysPerShard);
    const auto vals = make_values(kKeysPerShard);
    for (std::size_t s = 0; s < kShardCount; ++s) {
        for (std::size_t k = 0; k < kKeysPerShard; ++k) {
            shards[s].cache.set(keys[k], vals[k]);
        }
    }

    std::atomic<std::size_t> ready{0};
    std::atomic<bool> go{false};
    std::atomic<std::uint64_t> total_hits{0};

    std::vector<std::thread> workers;
    workers.reserve(num_threads);
    for (std::size_t t = 0; t < num_threads; ++t) {
        workers.emplace_back([&, t]() {
            std::uint64_t rng = make_seed(t);
            std::uint64_t local_hits = 0;
            // 每个线程固定访问自己的独立分片 t，隔离逻辑锁竞争，专注观察相邻分片伪共享
            ShardT& my_shard = shards[t % kShardCount];

            ready.fetch_add(1, std::memory_order_release);
            while (!go.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }

            for (std::size_t i = 0; i < ops_per_thread; ++i) {
                const std::size_t idx = static_cast<std::size_t>(xorshift64(rng) % kKeysPerShard);
                std::lock_guard<std::mutex> lock(my_shard.mutex);
                auto v = my_shard.cache.get(keys[idx]);
                if (v.has_value()) {
                    ++local_hits;
                }
            }
            total_hits.fetch_add(local_hits, std::memory_order_relaxed);
        });
    }

    while (ready.load(std::memory_order_acquire) < num_threads) {
        std::this_thread::yield();
    }
    const auto t0 = Clock::now();
    go.store(true, std::memory_order_release);
    for (auto& th : workers) {
        th.join();
    }
    const auto t1 = Clock::now();

    const double sec = std::chrono::duration<double>(t1 - t0).count();
    const double total_ops = static_cast<double>(num_threads) * static_cast<double>(ops_per_thread);
    const double qps = total_ops / sec;

    std::cout << "[Exp 2b: False Sharing Real LRUCache Shard | " << label << "]\n"
              << "  sizeof(Shard)  : " << sizeof(ShardT) << " B, alignof=" << alignof(ShardT) << " B\n"
              << "  &s[1] - &s[0]  : " << (addr1 - addr0) << " B (s[0] tail shares line with s[1] mutex: "
              << (shares_line ? "YES" : "NO") << ")\n"
              << "  Elapsed        : " << std::fixed << std::setprecision(4) << sec << " s\n"
              << "  Total QPS      : " << std::setprecision(0) << qps << " ops/s"
              << " (hits=" << total_hits.load() << ")\n";
}

// ============================================================================
// Exp 3: 锁竞争单模式入口（专供 perf stat 和 /usr/bin/time -v 单独包裹测量）
// ============================================================================
void run_exp3_lock_single(std::size_t shard_count, std::size_t num_threads) {
    constexpr std::size_t kKeySpace = 100000;
    constexpr std::size_t kTotalOps = 4000000;
    constexpr std::size_t kReadPct = 80;

    const auto r = run_sharded_workload(shard_count, num_threads, kKeySpace, kTotalOps, kReadPct);
    std::cout << "[Exp 3: Lock Contention | shards=" << shard_count
              << ", threads=" << num_threads
              << ", ops=" << kTotalOps << "]\n"
              << "  Elapsed   : " << std::fixed << std::setprecision(4) << r.elapsed_sec << " s\n"
              << "  Total QPS : " << std::setprecision(0) << r.qps << " ops/s\n"
              << "  Avg lat   : " << std::setprecision(1) << r.ns_per_op << " ns/op"
              << " (hits=" << r.hits << ")\n";
}

// ============================================================================
// Exp 4 (选做): Cache 局部性与工作集大小阶梯 (L2 / L3 / >L3, 100% get)
// ============================================================================
void run_exp4_locality_tier(const char* tier_name,
                            std::size_t key_space,
                            std::size_t num_threads) {
    constexpr std::size_t kTotalOps = 4000000;
    const auto r = run_sharded_workload(32, num_threads, key_space, kTotalOps, 100);
    const double approx_mb = (static_cast<double>(key_space) * 168.71) / (1024.0 * 1024.0);

    std::cout << "[Exp 4: Cache Locality | " << tier_name
              << " | keys=" << key_space
              << " (~" << std::fixed << std::setprecision(1) << approx_mb << " MB)"
              << ", threads=" << num_threads << "]\n"
              << "  Elapsed   : " << std::setprecision(4) << r.elapsed_sec << " s\n"
              << "  Total QPS : " << std::setprecision(0) << r.qps << " ops/s\n"
              << "  Avg cost  : " << std::setprecision(1) << r.ns_per_op << " ns/op (per total throughput)"
              << ", thread-side ~" << (r.ns_per_op * static_cast<double>(num_threads)) << " ns/op\n";
}

void print_usage(const char* prog) {
    std::cout << "Usage: " << prog << " --mode <MODE> [--threads N]\n"
              << "Modes:\n"
              << "  all                  : Run Exp 1 + Exp 2 + Exp 4\n"
              << "  scaling              : Exp 1 (1-shard vs 32-shard across 1/2/4/8 threads)\n"
              << "  false_sharing        : Exp 2a + 2b (both unaligned & aligned)\n"
              << "  fs_counter_unaligned : Exp 2a unaligned only (for perf stat)\n"
              << "  fs_counter_aligned   : Exp 2a aligned only (for perf stat)\n"
              << "  fs_cache_unaligned   : Exp 2b unaligned only (for perf stat)\n"
              << "  fs_cache_aligned     : Exp 2b aligned only (for perf stat)\n"
              << "  lock_1shard          : Exp 3 1-shard 8-thread (for perf stat / time -v)\n"
              << "  lock_32shard         : Exp 3 32-shard 8-thread (for perf stat / time -v)\n"
              << "  locality             : Exp 4 all 3 tiers (L2 / L3 / RAM)\n"
              << "  locality_l2          : Exp 4 L2 tier only (for perf stat)\n"
              << "  locality_l3          : Exp 4 L3 tier only (for perf stat)\n"
              << "  locality_ram         : Exp 4 >L3 RAM tier only (for perf stat)\n";
}

}  // namespace

int main(int argc, char** argv) {
    std::string mode = "all";
    std::size_t threads = 8;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--mode") == 0 && i + 1 < argc) {
            mode = argv[++i];
        } else if (std::strcmp(argv[i], "--threads") == 0 && i + 1 < argc) {
            threads = static_cast<std::size_t>(std::stoull(argv[++i]));
        } else if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0) {
            print_usage(argv[0]);
            return 0;
        }
    }

    if (mode == "all") {
        run_exp1_scaling();
        std::cout << "\n";
        run_false_sharing_counter<UnalignedSlot>("Unaligned", threads, 5000000);
        run_false_sharing_counter<AlignedSlot>("Aligned(64B)", threads, 5000000);
        std::cout << "\n";
        run_false_sharing_cache<UnalignedCacheShard>("Unaligned", threads, 500000);
        run_false_sharing_cache<AlignedCacheShard>("Aligned(64B)", threads, 500000);
        std::cout << "\n";
        run_exp4_locality_tier("L2_2k", 2000, threads);
        run_exp4_locality_tier("L3_50k", 50000, threads);
        run_exp4_locality_tier("RAM_1M", 1000000, threads);
    } else if (mode == "scaling") {
        run_exp1_scaling();
    } else if (mode == "false_sharing") {
        run_false_sharing_counter<UnalignedSlot>("Unaligned", threads, 5000000);
        run_false_sharing_counter<AlignedSlot>("Aligned(64B)", threads, 5000000);
        run_false_sharing_cache<UnalignedCacheShard>("Unaligned", threads, 500000);
        run_false_sharing_cache<AlignedCacheShard>("Aligned(64B)", threads, 500000);
    } else if (mode == "fs_counter_unaligned") {
        run_false_sharing_counter<UnalignedSlot>("Unaligned", threads, 5000000);
    } else if (mode == "fs_counter_aligned") {
        run_false_sharing_counter<AlignedSlot>("Aligned(64B)", threads, 5000000);
    } else if (mode == "fs_cache_unaligned") {
        run_false_sharing_cache<UnalignedCacheShard>("Unaligned", threads, 500000);
    } else if (mode == "fs_cache_aligned") {
        run_false_sharing_cache<AlignedCacheShard>("Aligned(64B)", threads, 500000);
    } else if (mode == "lock_1shard") {
        run_exp3_lock_single(1, threads);
    } else if (mode == "lock_32shard") {
        run_exp3_lock_single(32, threads);
    } else if (mode == "locality") {
        run_exp4_locality_tier("L2_2k", 2000, threads);
        run_exp4_locality_tier("L3_50k", 50000, threads);
        run_exp4_locality_tier("RAM_1M", 1000000, threads);
    } else if (mode == "locality_l2") {
        run_exp4_locality_tier("L2_2k", 2000, threads);
    } else if (mode == "locality_l3") {
        run_exp4_locality_tier("L3_50k", 50000, threads);
    } else if (mode == "locality_ram") {
        run_exp4_locality_tier("RAM_1M", 1000000, threads);
    } else {
        std::cerr << "Unknown mode: " << mode << "\n";
        print_usage(argv[0]);
        return 1;
    }

    return 0;
}