#include <string>
#include <optional>
#include <chrono>
#include <stdexcept>
#include <thread>
#include <gtest/gtest.h>

#include "lru_cache.hpp"

using namespace std::chrono_literals;

// 1. 非法容量防御：LRUCache(0) 抛出 std::invalid_argument
TEST(LRUCacheTest, InvalidCapacityThrows) {
    EXPECT_THROW(LRUCache(0), std::invalid_argument);
}

// 2. 基本读写删与空串区分：set/get/del、未命中返回 nullopt、空串 value("") 与未命中区分、size()/capacity()
TEST(LRUCacheTest, BasicSetGetDelAndEmptyValue) {
    LRUCache cache(10);
    cache.set("ABC", "abc");
    cache.set("XYZ", "");
    EXPECT_EQ(cache.get("ABC"), "abc");
    EXPECT_EQ(cache.get("abc"), std::nullopt);
    EXPECT_EQ(cache.get("XYZ"), "");
    EXPECT_EQ(cache.size(), 2);
    EXPECT_FALSE(cache.del("abc"));
    EXPECT_TRUE(cache.del("ABC"));
    EXPECT_EQ(cache.size(), 1);
    EXPECT_EQ(cache.capacity(), 10);
}

// 3. 覆盖写更新值并刷新热度：重复 set 已有 key 时更新 value、size 不增、且不再是最先被淘汰的 key
TEST(LRUCacheTest, OverwriteUpdatesValueAndRefreshesRecency) {
    LRUCache cache(2);
    cache.set("ABC", "abc");
    EXPECT_EQ(cache.size(), 1);
    cache.set("ABC", "XYZ");
    EXPECT_EQ(cache.size(), 1);
    cache.set("A", "A");
    EXPECT_EQ(cache.size(), 2);
    cache.set("ABC", "X");
    cache.set("B", "B");
    EXPECT_EQ(cache.get("ABC"), "X");
    EXPECT_FALSE(cache.get("A").has_value());
    EXPECT_TRUE(cache.get("B").has_value());
}

// 4. 满容量 LRU 淘汰：连续写入超过 capacity 个 key，验证最久未使用的 key 被淘汰且 size == capacity
TEST(LRUCacheTest, EvictsLeastRecentlyUsedWhenFull) {
    LRUCache cache(5);
    cache.set("A", "Q");
    cache.set("B", "Q");
    cache.set("C", "Q");
    cache.set("D", "Q");
    cache.set("E", "Q");
    cache.set("F", "Q");
    cache.set("G", "Q");

    EXPECT_EQ(cache.size(), 5);
    EXPECT_FALSE(cache.get("A").has_value());
    EXPECT_FALSE(cache.get("B").has_value());
    EXPECT_TRUE(cache.get("C").has_value());
    EXPECT_TRUE(cache.get("D").has_value());
    EXPECT_TRUE(cache.get("E").has_value());
    EXPECT_TRUE(cache.get("F").has_value());
    EXPECT_TRUE(cache.get("G").has_value());
}

// 5. get() 刷新热度改变淘汰顺序：容量 2 写入 A/B 后 get(A) 再写 C，验证淘汰 B 而保留 A
TEST(LRUCacheTest, GetRefreshesRecencyOrder) {
    LRUCache cache(2);
    cache.set("A", "a");
    cache.set("B", "b");
    EXPECT_EQ(cache.get("A").value(), "a");
    cache.set("C", "c");
    EXPECT_FALSE(cache.get("B").has_value());
    EXPECT_TRUE(cache.get("A").has_value());
}

// 6. TTL 有效期内命中与过期后惰性删除：50ms TTL 立即 get 命中；休眠 80ms 后 get 返回 nullopt 且 size 减 1
TEST(LRUCacheTest, TtlActiveThenLazyEvictionOnGet) {
    LRUCache cache(2);
    cache.set_with_ttl_ms("A", "a", 50);
    EXPECT_TRUE(cache.get("A").has_value());
    EXPECT_EQ(cache.size(), 1);

    std::this_thread::sleep_for(100ms);
    EXPECT_FALSE(cache.get("A").has_value());
    EXPECT_EQ(cache.size(), 0);
}

// 7. ttl() 三态语义与覆写切换：不存在返回 -2、永不过期返回 -1、有 TTL 返回 > 0；
// 覆写去掉 TTL 恢复 -1；过期后 del 返回 false、ttl 返回 -2
TEST(LRUCacheTest, TtlSemanticsAndOverwriteSwitch) {
    LRUCache cache(3);
    cache.set("A", "a"); // never expire
    cache.set_with_ttl_ms("B", "b", 500); // expire after 500ms

    EXPECT_EQ(cache.ttl("Z"), -2);
    EXPECT_EQ(cache.ttl("A"), -1);
    EXPECT_TRUE(cache.ttl("B") > 0);

    cache.set("B", "b");
    EXPECT_EQ(cache.ttl("B"), -1);

    cache.set_with_ttl_ms("C", "c", 50);
    std::this_thread::sleep_for(80ms);
    EXPECT_EQ(cache.size(), 3);
    EXPECT_FALSE(cache.del("C"));
    EXPECT_EQ(cache.size(), 2);

    cache.set_with_ttl_ms("C", "c", 50);
    std::this_thread::sleep_for(80ms);
    EXPECT_EQ(cache.size(), 3);
    EXPECT_EQ(cache.ttl("C"), -2);
    EXPECT_EQ(cache.size(), 2);
}

// 8. 传入已过期的绝对时间戳：新 key 不写入；若 key 原先存在则直接删除且 size 减 1
TEST(LRUCacheTest, SetWithAlreadyExpiredTimestampDeletesExisting) {
    LRUCache cache(2);
    cache.set("A", "a");
    cache.set("B", "b", LRUCache::now_unix_ms() - 10);
    EXPECT_FALSE(cache.get("B").has_value());
    cache.set("A", "b", LRUCache::now_unix_ms() - 10);
    EXPECT_FALSE(cache.get("A").has_value());
    EXPECT_EQ(cache.size(), 0);
}

// 9. 定期采样清理 evict_expired_sample：不调用 get，
// 验证已过期 key 被清理且返回准确清理数量，未过期 key 完好保留
TEST(LRUCacheTest, EvictExpiredSampleRemovesExpiredAndKeepsLive) {
    LRUCache cache(5);
    cache.set_with_ttl_ms("A", "c", 150);
    cache.set_with_ttl_ms("B", "c", 50);
    cache.set_with_ttl_ms("C", "c", 50);
    cache.set_with_ttl_ms("D", "c", 50);
    cache.set_with_ttl_ms("E", "c", 50);

    std::this_thread::sleep_for(80ms);
    EXPECT_EQ(cache.evict_expired_sample(10), 4);
    EXPECT_EQ(cache.size(), 1);
    EXPECT_EQ(cache.get("A").value(), "c");
}

// 10. 短串(SSO)与长串(>32B)高频混合压测：小容量(如 32)下数千次混合 set/满容量复用/get/del/采样，
// 配合 debug-asan 专门验证 string_view key 0 UAF / 0 泄漏
TEST(LRUCacheTest, ShortAndLongKeysStressUnderAsan) {
    LRUCache cache(32);
    for (int i = 0; i < 5000; ++i) {
        std::string key;
        if (i % 2 != 0) key = "k" + std::to_string(i % 100);
        else key = std::string(40, 'x') + std::to_string(i % 100);
        std::string val = "v_" + key;

        if (i % 3 == 0) cache.set(key, val);
        else if (i % 3 == 1) cache.set(key, val, LRUCache::now_unix_ms() + 5);
        else cache.set(key, val, LRUCache::now_unix_ms() - 1);

        std::string probe_key = key;
        if (auto res = cache.get(probe_key); res != std::nullopt) {
            EXPECT_EQ(*res, "v_" + probe_key);
        }
        if (int j = i - 7; j >= 0) {
            probe_key = j % 2 == 0 ? 
                std::string(40, 'x') + std::to_string(j % 100) : 
                "k" + std::to_string(j % 100);
            if (auto res = cache.get(probe_key); res != std::nullopt) {
                EXPECT_EQ(*res, "v_" + probe_key);
            }
        }
        if (i % 5 == 0) cache.del(key);
        if (i % 7 == 0) cache.ttl(key);
        if (i % 59 == 0) cache.evict_expired_sample(16);

        EXPECT_LE(cache.size(), cache.capacity());
    }
    cache.evict_expired_sample(32);
}

// 11. 更新已有 key TTL、不存在返回 false、传过去时间立即删除并返回 true
TEST(LRUCacheTest, ExpireUpdatesTtlAndHandlesImmediateExpiry) {
    LRUCache cache(3);
    cache.set("A", "a");
    EXPECT_FALSE(cache.expire("B", LRUCache::now_unix_ms() + 10));
    // 调整 TTL 至 5s，防止预期外的抖动导致测试失败
    EXPECT_TRUE(cache.expire("A", LRUCache::now_unix_ms() + 5000));
    cache.set_with_ttl_ms("B", "b", 10);
    EXPECT_EQ(cache.size(), 2);
    std::this_thread::sleep_for(20ms);
    EXPECT_EQ(cache.size(), 2);
    EXPECT_FALSE(cache.expire("B", LRUCache::now_unix_ms() + 10));
    EXPECT_EQ(cache.size(), 1);
    EXPECT_EQ(cache.get("A").value(), "a");
    EXPECT_TRUE(cache.ttl("A") > 0);
    EXPECT_TRUE(cache.expire("A", LRUCache::now_unix_ms() - 1));
    EXPECT_EQ(cache.size(), 0);
}