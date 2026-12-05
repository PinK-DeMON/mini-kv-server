#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <thread>
#include <random>

#include "sharded_lru_cache.hpp"

namespace {

int64_t now_unix_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

// 非法参数校验
TEST(ShardedLRUCacheTest, InvalidArgumentThrows) {
    EXPECT_THROW(ShardedLRUCache(0), std::invalid_argument);
    EXPECT_THROW(ShardedLRUCache(5, 0), std::invalid_argument);
    EXPECT_THROW(ShardedLRUCache(5, 5), std::invalid_argument);
}

// 默认分片数、自定义分片数与自动退化分片数检验
TEST(ShardedLRUCacheTest, BasicCreateSetGetDelTtlEvict) {
    ShardedLRUCache c1(64);
    ShardedLRUCache c2(6);
    ShardedLRUCache c3(64, 16);
    EXPECT_EQ(c1.shard_count(), 32); // default 32 shards
    EXPECT_EQ(c2.shard_count(), 1);  // shrink to 1 shard
    EXPECT_EQ(c3.shard_count(), 16); // assign 16 shards
}

// 1. 基本读写、覆盖更新、删除与不存在的 Key
TEST(ShardedLRUCacheTest, BasicSetGetOverwriteDelete) {
    ShardedLRUCache cache(128, 32);

    EXPECT_EQ(cache.size(), 0u);
    EXPECT_EQ(cache.capacity(), 128u);
    EXPECT_EQ(cache.get("missing"), std::nullopt);
    EXPECT_FALSE(cache.del("missing"));

    cache.set("k1", "v1");
    cache.set("k2", "v2");
    EXPECT_EQ(cache.size(), 2u);
    EXPECT_EQ(cache.get("k1"), "v1");
    EXPECT_EQ(cache.get("k2"), "v2");

    // 覆盖已有 Key，容量占用不变
    cache.set("k1", "v1_updated");
    EXPECT_EQ(cache.size(), 2u);
    EXPECT_EQ(cache.get("k1"), "v1_updated");

    // 删除与幂等删除
    EXPECT_TRUE(cache.del("k1"));
    EXPECT_EQ(cache.get("k1"), std::nullopt);
    EXPECT_EQ(cache.size(), 1u);
    EXPECT_FALSE(cache.del("k1"));
}

// 2. 单分片退化下的精确 LRU 淘汰与访问刷新顺序
TEST(ShardedLRUCacheTest, SingleShardExactLruEviction) {
    ShardedLRUCache cache(3, 1);

    cache.set("A", "1");
    cache.set("B", "2");
    cache.set("C", "3");

    // 访问 A，使其成为最近使用；此时最久未使用变为 B
    EXPECT_EQ(cache.get("A"), "1");

    // 写入 D，应淘汰 B
    cache.set("D", "4");
    EXPECT_EQ(cache.size(), 3u);
    EXPECT_EQ(cache.get("B"), std::nullopt);
    EXPECT_EQ(cache.get("A"), "1");
    EXPECT_EQ(cache.get("C"), "3");
    EXPECT_EQ(cache.get("D"), "4");
}

// 3. 相对 TTL 过期、惰性删除与 ttl() 返回值语义
TEST(ShardedLRUCacheTest, TtlExpirationAndSemantics) {
    ShardedLRUCache cache(128, 32);

    // 不存在 -> -2；永不过期 -> -1
    EXPECT_EQ(cache.ttl("none"), -2);
    cache.set("persist", "val");
    EXPECT_EQ(cache.ttl("persist"), -1);

    // 设置较宽松的存活 TTL，避免 VM 调度抖动误报
    cache.set_with_ttl_ms("alive", "yes", 5000);
    EXPECT_GT(cache.ttl("alive"), 0);
    EXPECT_EQ(cache.get("alive"), "yes");

    // 设置短 TTL 并等待其过期
    cache.set_with_ttl_ms("short", "bye", 30);
    std::this_thread::sleep_for(std::chrono::milliseconds(60));

    EXPECT_EQ(cache.get("short"), std::nullopt);
    EXPECT_EQ(cache.ttl("short"), -2);
    EXPECT_EQ(cache.get("alive"), "yes");
}

// 4. expire() 续期与绝对时间戳（AOF 恢复接口）
TEST(ShardedLRUCacheTest, ExpireAndAbsoluteUnixMs) {
    ShardedLRUCache cache(128, 32);

    EXPECT_FALSE(cache.expire("missing", now_unix_ms() + 1000));

    cache.set("k", "v");
    EXPECT_TRUE(cache.expire("k", now_unix_ms() + 5000));
    EXPECT_GT(cache.ttl("k"), 0);

    // 覆盖写不带 TTL 时应清除过期时间（恢复为永不过期，与 Redis 语义一致）
    cache.set("k", "v2");
    EXPECT_EQ(cache.ttl("k"), -1);

    // 写入已经过期的绝对时间戳，应不可读
    cache.set("expired_abs", "old", now_unix_ms() - 1000);
    EXPECT_EQ(cache.get("expired_abs"), std::nullopt);

    // 写入未来的绝对时间戳，应正常可读且有正 TTL
    cache.set("future_abs", "ok", now_unix_ms() + 5000);
    EXPECT_EQ(cache.get("future_abs"), "ok");
    EXPECT_GT(cache.ttl("future_abs"), 0);
}

// 5. 短 Key (SSO) 与长 Key (>15B 堆分配) 跨分片混合读写删（配合 ASan 验证生命周期）
TEST(ShardedLRUCacheTest, ShortAndLongKeysAcrossShards) {
    ShardedLRUCache cache(512, 32);

    for (int i = 0; i < 2000; ++i) {
        std::string key = (i % 2 == 0)
            ? ("k_" + std::to_string(i))
            : ("very_long_heap_allocated_key_prefix_" + std::to_string(i));
        std::string val = "value_payload_" + std::to_string(i);
        cache.set(key, val);
        EXPECT_EQ(cache.get(key), val);
    }
    EXPECT_LE(cache.size(), cache.capacity());
}

TEST(ShardedLRUCacheTest, EvictFairness) {
    ShardedLRUCache cache(2048, 32);
    for (int i = 0; i < 200; ++i) {
        cache.set_with_ttl_ms("k_" + std::to_string(i), "v_" + std::to_string(i), 1);
    }
    EXPECT_EQ(cache.evict_expired_sample(0), 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    std::size_t size = cache.size();
    int evicted = 0;
    for (int i = 0; i < 100; ++i) {
        std::size_t current_evict = cache.evict_expired_sample(10);
        evicted += current_evict;
        EXPECT_LE(current_evict, 10);
        if (cache.size() == 0) break;
    }
    EXPECT_EQ(cache.size(), 0);
    EXPECT_EQ(evicted, size);
}

TEST(ShardedLRUCacheTest, WithLockContractAndConcurrentOrder) {
    ShardedLRUCache cache(1024, 32);

    // (1) void 返回值回调
    cache.with_lock("k1", [](LRUCache& shard_cache) {
        shard_cache.set("k1", "v1");
    });
    EXPECT_EQ(cache.get("k1"), "v1");

    // (2) 非 void 返回值：原子化的 SETNX（不存在才写入）
    auto set_if_absent = [&](std::string key, std::string val) -> bool {
        return cache.with_lock(key, [key, val](LRUCache& shard_cache) -> bool {
            if (shard_cache.get(key).has_value()) {
                return false;
            }
            shard_cache.set(key, val);
            return true;
        });
    };
    EXPECT_FALSE(set_if_absent("k1", "v1_new"));
    EXPECT_EQ(cache.get("k1"), "v1");
    EXPECT_TRUE(set_if_absent("k2", "v2"));
    EXPECT_EQ(cache.get("k2"), "v2");

    // (3) 非 void 返回值：原子化的 GETSET（返回旧值并写入新值）
    auto old_val = cache.with_lock("k2", [](LRUCache& shard_cache) {
        auto prev = shard_cache.get("k2");
        shard_cache.set("k2", "v2_updated");
        return prev;
    });
    EXPECT_EQ(old_val, "v2");
    EXPECT_EQ(cache.get("k2"), "v2_updated");

    // (4) 并发顺序一致性（模拟 Day 17 锁内追加 AOF，锁序固定为 shard.mutex -> log_mutex）
    constexpr int kThreads = 8;
    constexpr int kItersPerThread = 1000;
    const std::string hot_key = "aof_order_key";

    std::mutex log_mutex;
    std::vector<std::string> simulated_aof_log;
    simulated_aof_log.reserve(static_cast<std::size_t>(kThreads * kItersPerThread));

    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&, t]() {
            for (int i = 0; i < kItersPerThread; ++i) {
                std::string val = "t" + std::to_string(t) + "_i" + std::to_string(i);
                cache.with_lock(hot_key, [&](LRUCache& shard_cache) {
                    shard_cache.set(hot_key, val);
                    std::lock_guard<std::mutex> log_lock(log_mutex);
                    simulated_aof_log.push_back(val);
                });
            }
        });
    }
    for (auto& th : workers) {
        th.join();
    }

    ASSERT_EQ(simulated_aof_log.size(), static_cast<std::size_t>(kThreads * kItersPerThread));
    EXPECT_EQ(cache.get(hot_key), simulated_aof_log.back());
}
// 热点单 Key 极限竞争：验证所有单 Key 操作与 with_lock 并发无死锁、无数据竞争
TEST(ShardedLRUCacheTest, HotKeyContention) {
    ShardedLRUCache cache(128, 32);
    const std::string hot_key = "single_hot_key";

    constexpr int kThreads = 8;
    constexpr int kOpsPerThread = 2000;

    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&, t]() {
            std::mt19937 rng(static_cast<std::uint32_t>(1000 + t));
            for (int i = 0; i < kOpsPerThread; ++i) {
                switch (rng() % 7) {
                    case 0:
                        cache.set(hot_key, "val_" + std::to_string(i));
                        break;
                    case 1:
                        cache.set_with_ttl_ms(hot_key, "ttl_val_" + std::to_string(i), 50);
                        break;
                    case 2:
                        (void)cache.get(hot_key);
                        break;
                    case 3:
                        (void)cache.del(hot_key);
                        break;
                    case 4:
                        (void)cache.expire(hot_key, now_unix_ms() + 500);
                        break;
                    case 5:
                        (void)cache.ttl(hot_key);
                        break;
                    case 6:
                        cache.with_lock(hot_key, [&](LRUCache& shard_cache) {
                            if (shard_cache.get(hot_key).has_value()) {
                                shard_cache.set(hot_key, "hook_" + std::to_string(i));
                            }
                        });
                        break;
                }
            }
        });
    }
    for (auto& th : workers) {
        th.join();
    }

    EXPECT_LE(cache.size(), 1u);
}

// 跨分片混合负载 + 后台并发 size() / evict_expired_sample()（重点验证跨分片锁与原子游标）
TEST(ShardedLRUCacheTest, MixedWorkloadWithConcurrentMaintenance) {
    ShardedLRUCache cache(2048, 32);

    constexpr int kWorkerThreads = 4;
    constexpr int kOpsPerWorker = 3000;
    constexpr int kKeySpace = 1024;

    std::vector<std::string> keys;
    keys.reserve(kKeySpace);
    for (int i = 0; i < kKeySpace; ++i) {
        keys.push_back((i % 2 == 0)
            ? ("k_" + std::to_string(i))
            : ("long_heap_key_prefix_for_asan_tsan_" + std::to_string(i)));
    }

    std::atomic<bool> stop{false};

    // 维护线程 1：持续读取近似总大小
    std::thread size_reader([&]() {
        while (!stop.load(std::memory_order_relaxed)) {
            std::size_t sz = cache.size();
            EXPECT_LE(sz, cache.capacity());
        }
    });

    // 维护线程 2：持续小预算轮询采样清理过期 Key
    std::thread evictor([&]() {
        while (!stop.load(std::memory_order_relaxed)) {
            std::size_t evicted = cache.evict_expired_sample(20);
            EXPECT_LE(evicted, 20u);
        }
    });

    // 业务线程：随机混合读写删与短 TTL 写入
    std::vector<std::thread> workers;
    workers.reserve(kWorkerThreads);
    for (int t = 0; t < kWorkerThreads; ++t) {
        workers.emplace_back([&, t]() {
            std::mt19937 rng(static_cast<std::uint32_t>(2000 + t));
            for (int i = 0; i < kOpsPerWorker; ++i) {
                const std::string& key = keys[rng() % kKeySpace];
                switch (rng() % 5) {
                    case 0:
                        cache.set(key, "v_" + std::to_string(i));
                        break;
                    case 1:
                        cache.set_with_ttl_ms(key, "tv_" + std::to_string(i), 5);
                        break;
                    case 2:
                        (void)cache.get(key);
                        break;
                    case 3:
                        (void)cache.del(key);
                        break;
                    case 4:
                        (void)cache.ttl(key);
                        break;
                }
            }
        });
    }

    for (auto& th : workers) {
        th.join();
    }
    stop.store(true, std::memory_order_relaxed);
    size_reader.join();
    evictor.join();

    EXPECT_LE(cache.size(), cache.capacity());
}
}  // namespace