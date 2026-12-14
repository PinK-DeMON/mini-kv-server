#pragma once
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <list>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <iterator>

class LRUCache {
public:
    explicit LRUCache(std::size_t capacity) : capacity_(capacity) {
        if (capacity == 0) throw std::invalid_argument("Capacity must be greater than 0!");
        cache_.reserve(capacity);
    }

    LRUCache(const LRUCache&) = delete;
    LRUCache& operator=(const LRUCache&) = delete;
    LRUCache(LRUCache&&) = delete;
    LRUCache& operator=(LRUCache&&) = delete;

    static std::int64_t now_unix_ms() {
        auto time = std::chrono::system_clock::now().time_since_epoch();
        return std::chrono::duration_cast<std::chrono::milliseconds>(time).count();
    }

    void set(std::string key, std::string value, std::optional<std::int64_t> expire_at_unix_ms = std::nullopt) {
        const std::int64_t now_ms = now_unix_ms();
        if (expire_at_unix_ms != std::nullopt && *expire_at_unix_ms <= now_ms) {
            if (auto it = cache_.find(key); it != cache_.end()) {
                auto list_it = it->second;
                cache_.erase(it);
                cache_list_.erase(list_it);
            }
            return;
        }

        std::optional<std::chrono::steady_clock::time_point> time;
        if (expire_at_unix_ms == std::nullopt) time = std::nullopt;
        else {
            time = std::chrono::steady_clock::now() 
                + std::chrono::milliseconds(*expire_at_unix_ms - now_ms);
        }

        // key already exists
        if (auto it = cache_.find(key); it != cache_.end()) {
            it->second->value = std::move(value);
            it->second->expire_at = time;
            cache_list_.splice(cache_list_.begin(), cache_list_, it->second);
        }
        else {
            // cache not full
            if (cache_.size() < capacity_) {
                cache_list_.push_front(Node{std::move(key), std::move(value), time});
                auto it = cache_list_.begin();
                cache_.emplace(it->key, it);
            }
            // cache full
            else {
                auto it = std::prev(cache_list_.end());
                auto node = cache_.extract(it->key);
                it->value = std::move(value);
                it->key = std::move(key);
                it->expire_at = time;
                node.key() = it->key;
                cache_.insert(std::move(node));
                cache_list_.splice(cache_list_.begin(), cache_list_, it);
            }
        }
    }

    void set_with_ttl_ms(std::string key, std::string value, std::int64_t ttl_ms) {
        set(std::move(key), std::move(value), now_unix_ms() + ttl_ms);
    }

    bool expire(std::string_view key, std::int64_t expire_at_unix_ms) {
        if (auto it = cache_.find(key); it != cache_.end()) {
            const auto now_ms = now_unix_ms();
            const auto now = std::chrono::steady_clock::now();
            auto list_it = it->second;

            // found and not expired
            if (list_it->expire_at == std::nullopt || *(list_it->expire_at) > now) {
                if (expire_at_unix_ms <= now_ms) {
                    cache_.erase(it);
                    cache_list_.erase(list_it);
                    return true;
                }
                else {
                    list_it->expire_at = now + std::chrono::milliseconds(expire_at_unix_ms - now_ms);
                    return true;
                }
            }
            // found but expired
            else {
                cache_.erase(it);
                cache_list_.erase(list_it);
                return false;
            }
        }
        // not found
        return false;
    }

    std::optional<std::string> get(std::string_view key) {
        if (auto it = cache_.find(key); it != cache_.end()) {
            auto list_it = it->second;
            if (list_it->expire_at == std::nullopt 
                || *(list_it->expire_at) > std::chrono::steady_clock::now()) {
                cache_list_.splice(cache_list_.begin(), cache_list_, list_it);
                return list_it->value;
            }
            else {
                cache_.erase(it);
                cache_list_.erase(list_it);
                return std::nullopt;
            }
        }
        return std::nullopt;
    }

    bool del(std::string_view key) {
        if (auto it = cache_.find(key); it != cache_.end()) {
            auto list_it = it->second;
            if (list_it->expire_at == std::nullopt 
                || *(list_it->expire_at) > std::chrono::steady_clock::now()) {
                cache_.erase(it);
                cache_list_.erase(list_it);
                return true;
            }
            else {
                cache_.erase(it);
                cache_list_.erase(list_it);
                return false;
            }
        }
        return false;
    }

    std::int64_t ttl(std::string_view key) {
        if (auto it = cache_.find(key); it != cache_.end()) {
            auto now = std::chrono::steady_clock::now();
            auto list_it = it->second;

            // found and never expire
            if (list_it->expire_at == std::nullopt) return -1;
            // found and already expired
            else if (*(list_it->expire_at) <= now) {
                cache_.erase(it);
                cache_list_.erase(list_it);
                return -2;
            }
            // found and active
            else return std::chrono::duration_cast<std::chrono::milliseconds>(*(list_it->expire_at) - now).count();
        }
        // not found
        return -2;
    }

    std::size_t size() const {
        return cache_list_.size();
    }
    
    std::size_t capacity() const {
        return capacity_;
    }

    std::size_t evict_expired_sample(std::size_t max_samples) {
        std::size_t count = 0;
        const auto now = std::chrono::steady_clock::now();
        auto it = cache_list_.end();
        while (max_samples > 0 && it != cache_list_.begin()) {
            --it;
            --max_samples;
            if (it->expire_at.has_value() && *(it->expire_at) <= now) {
                cache_.erase(it->key);
                it = cache_list_.erase(it);
                ++count;
            }
        }
        return count;
    }
private:
    std::size_t capacity_;

    struct Node {
        std::string key;
        std::string value;
        std::optional<std::chrono::steady_clock::time_point> expire_at = std::nullopt;
    };

    std::list<Node> cache_list_;
    std::unordered_map<std::string_view, std::list<Node>::iterator> cache_;
};