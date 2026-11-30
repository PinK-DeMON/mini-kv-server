#pragma once
#include <string>
#include <utility>

template <bool IsNoexcept = true>
class KVEntry {
public:
    // 跨对象共享计数器
    inline static int copy_count = 0;
    inline static int move_count = 0;
    // 默认构造函数
    KVEntry() = default;
    // 给定键值对构造函数
    KVEntry(const std::string& key, const std::string& val) : key_(key), val_(val) {}
    // 拷贝构造函数
    KVEntry(const KVEntry& entry) : key_(entry.key_), val_(entry.val_) {
        copy_count++;
    }
    // 移动构造函数
    KVEntry(KVEntry&& entry) noexcept(IsNoexcept) : key_(std::move(entry.key_)), val_(std::move(entry.val_)) {
        move_count++;
    }
    // 移动赋值函数
    KVEntry& operator=(KVEntry&& entry) noexcept {
        if (this != &entry) {
            move_count++;
            key_ = std::move(entry.key_);
            val_ = std::move(entry.val_);
        }
        return *this;
    }

    static void reset_counts() {
        copy_count = 0;
        move_count = 0;
    }

    bool equal(const std::string& k, const std::string& v) const {
        return key_ == k && val_ == v;
    }

    bool equal(const KVEntry& entry) const {
        return key_ == entry.key_ && val_ == entry.val_;
    }

    bool isEmpty() const {
        return key_ == "" && val_ == "";
    }
private:
    std::string key_;
    std::string val_;
};