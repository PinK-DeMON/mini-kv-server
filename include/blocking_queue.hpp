#pragma once
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <utility>

template <typename T>
class BlockingQueue {
public:
    explicit BlockingQueue(std::size_t capacity) : capacity_(capacity) {
        if (capacity == 0) throw std::invalid_argument("Capacity must be greater than 0!");
        // data_.resize(capacity); 
        // resize 默认把队列全部用空元素填满了，push 会被一直卡住无法执行
    }

    // 禁用拷贝构造/拷贝赋值/移动构造/移动赋值
    BlockingQueue(const BlockingQueue&) = delete;
    BlockingQueue& operator=(const BlockingQueue&) = delete;
    BlockingQueue(BlockingQueue&&) = delete;
    BlockingQueue& operator=(BlockingQueue&&) = delete;

    // 插入元素
    bool push(const T& value) {
        return emplace(value);
    }

    bool push(T&& value) {
        return emplace(std::move(value));
    }

    template <typename... Args>
    bool emplace(Args&&... args) {
        std::unique_lock<std::mutex> lock(mutex_);
        not_full_.wait(lock, [this] { return closed_ || capacity_ > data_.size(); });
        if (closed_) return false;
        data_.emplace_back(std::forward<Args>(args)...);
        lock.unlock();
        not_empty_.notify_one();
        return true;
    }

    // 弹出元素
    std::optional<T> pop() {
        std::unique_lock<std::mutex> lock(mutex_);
        not_empty_.wait(lock, [this] { return closed_ || !data_.empty(); });
        if (data_.empty()) {
            return std::nullopt;
        }
        std::optional<T> value(std::move(data_.front()));
        data_.pop_front();
        lock.unlock();
        not_full_.notify_one();
        return value;
    }

    // 优雅停机
    void close() {
        std::unique_lock<std::mutex> lock(mutex_);
        if (closed_) return;
        closed_ = true;
        lock.unlock();
        not_empty_.notify_all();
        not_full_.notify_all();
    }

    std::size_t size() const {
        std::lock_guard<std::mutex> grd(mutex_);
        return data_.size();
    }

    bool isEmpty() const {
        std::lock_guard<std::mutex> grd(mutex_);
        return data_.empty();
    }

    bool isClosed() const {
        std::lock_guard<std::mutex> grd(mutex_);
        return closed_;
    }
private:
    mutable std::mutex mutex_;
    std::condition_variable not_empty_;
    std::condition_variable not_full_;
    std::deque<T> data_;
    std::size_t capacity_ = 0;
    bool closed_ = false;
};