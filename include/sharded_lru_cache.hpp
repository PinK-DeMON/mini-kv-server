#pragma once
#include <mutex>
#include <cstddef>
#include <cstdint>
#include <vector>
#include <list>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <functional>
#include <atomic>
#include <memory>
#include <algorithm>
#include <type_traits>

#include "lru_cache.hpp"

class ShardedLRUCache {
public:
    explicit ShardedLRUCache(std::size_t total_capacity, std::size_t shard_count = 32) :
        total_capacity_(total_capacity), shard_count_(shard_count) {
        if (total_capacity == 0) throw std::invalid_argument("Capacity must be greater than 0!");
        if (shard_count == 0) throw std::invalid_argument("Shard count must be greater than 0!");

        // 校验 shard_count 是否是 2 的幂次
        if (!is_power_of_two(shard_count)) {
            throw std::invalid_argument("Shard count must be a non-zero power of two!");
        }
        if (total_capacity < shard_count) shard_count_ = 1; // 强制改为 1 分片（即不分片）

        shards_.reserve(shard_count_);
        std::size_t shard_size = total_capacity_ / shard_count_;
        std::size_t left = total_capacity_ % shard_count_;
        for (std::size_t i = 0; i < shard_count_; ++i) {
            const std::size_t cap = shard_size + (i < left ? 1 : 0);
            shards_.emplace_back(std::make_unique<Shard>(cap));
        }
    }

    ShardedLRUCache(const ShardedLRUCache&) = delete;
    ShardedLRUCache& operator=(const ShardedLRUCache&) = delete;
    ShardedLRUCache(ShardedLRUCache&&) = delete;
    ShardedLRUCache& operator=(ShardedLRUCache&&) = delete;

    void set(std::string key, std::string value, std::optional<std::int64_t> expire_at_unix_ms = std::nullopt) {
        Shard& shard = get_shard(key);
        std::lock_guard<std::mutex> lock(shard.mtx);
        shard.cache.set(std::move(key), std::move(value), expire_at_unix_ms);
    }

    void set_with_ttl_ms(std::string key, std::string value, std::int64_t ttl_ms) {
        Shard& shard = get_shard(key);
        std::lock_guard<std::mutex> lock(shard.mtx);
        shard.cache.set_with_ttl_ms(std::move(key), std::move(value), ttl_ms);
    }

    bool expire(std::string_view key, std::int64_t expire_at_unix_ms) {
        Shard& shard = get_shard(key);
        std::lock_guard<std::mutex> lock(shard.mtx);
        return shard.cache.expire(key, expire_at_unix_ms);
    }

    std::optional<std::string> get(std::string_view key) {
        Shard& shard = get_shard(key);
        std::lock_guard<std::mutex> lock(shard.mtx);
        return shard.cache.get(key);
    }

    bool del(std::string_view key) {
        Shard& shard = get_shard(key);
        std::lock_guard<std::mutex> lock(shard.mtx);
        return shard.cache.del(key);
    }

    std::int64_t ttl(std::string_view key) {
        Shard& shard = get_shard(key);
        std::lock_guard<std::mutex> lock(shard.mtx);
        return shard.cache.ttl(key);
    }

    std::size_t evict_expired_sample(std::size_t max_samples) {
        if (max_samples == 0) return 0;
        else {
            std::size_t count = 0;
            std::size_t base = max_samples / shard_count_;
            std::size_t rem = max_samples % shard_count_;
            std::size_t visit_count = std::min(max_samples, shard_count_);
            std::size_t start = flag.fetch_add(rem, std::memory_order_relaxed);

            for (std::size_t i = 0; i < visit_count; ++i) {
                Shard& current = *shards_[(start + i) & (shard_count_ - 1)];
                std::lock_guard<std::mutex> lock(current.mtx);
                count += current.cache.evict_expired_sample(base + (i < rem ? 1 : 0));
            }
            return count;
        }
    }

    template <typename Func>
    decltype(auto) with_lock(std::string_view key, Func&& fn) {
        // 禁止回调函数返回引用
        using Ret = std::invoke_result_t<Func, LRUCache&>;
        static_assert(!std::is_reference_v<Ret>,
                    "with_lock callback must not return a reference");

        Shard& shard = get_shard(key);
        std::lock_guard<std::mutex> lock(shard.mtx);
        return std::forward<Func>(fn)(shard.cache);
    }

    std::size_t size() const {
        std::size_t size = 0;
        for (const auto& it : shards_) {
            std::lock_guard<std::mutex> grd(it->mtx);
            size += it->cache.size();
        }
        return size;
    }

    std::size_t capacity() const {
        return total_capacity_;
    }

    std::size_t shard_count() const {
        return shard_count_;
    }
private:
    std::size_t total_capacity_;
    std::size_t shard_count_;
    std::atomic<std::size_t> flag{0};
    
    struct alignas(64) Shard {
        mutable std::mutex mtx;
        LRUCache cache;
        explicit Shard(std::size_t capacity) : cache(capacity) {}
    };
    static_assert(alignof(Shard) == 64, "Shard must be 64-byte cache-line aligned");
    static_assert(sizeof(Shard) % 64 == 0, "Shard size must be a multiple of 64 bytes");
    std::vector<std::unique_ptr<Shard>> shards_;

    constexpr bool is_power_of_two(std::size_t n) noexcept {
        return n != 0 && (n & (n - 1)) == 0;
    }

    Shard& get_shard(std::string_view key) noexcept {
        std::size_t h = std::hash<std::string_view>{}(key);
        h ^= (h >> 32);
        return *shards_[h & (shard_count_ - 1)];
    }
};