#pragma once

#include <unistd.h> // ::close

class FdGuard {
public:
    // 构造函数：接管 fd（默认 -1 表示空/无效），加 explicit 防止 int 隐式转换
    explicit FdGuard(int fd = -1) noexcept {
        fd_ = fd;
    }

    // 析构函数：如果 fd_ 有效，自动关闭
    ~FdGuard() noexcept {
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }

    // 禁止拷贝构造与拷贝赋值
    FdGuard(const FdGuard&) = delete;
    FdGuard& operator=(const FdGuard&) = delete;

    // 移动构造与移动赋值（建议都标 noexcept）
    FdGuard(FdGuard&& other) noexcept {
        fd_ = other.fd_;
        other.fd_ = -1;
    };
    FdGuard& operator=(FdGuard&& other) noexcept {
        if (this != &other) {
            if (fd_ >= 0) {
                ::close(fd_);
            }
            fd_ = other.fd_;
            other.fd_ = -1;
        }
        return *this;
    };

    // 常用查询与操作接口
    int get() const noexcept {
        return fd_;
    };
    bool valid() const noexcept {
        return fd_ >= 0 ? true : false;
    };
    explicit operator bool() const noexcept {
        return fd_ >= 0 ? true : false;
    };

    void reset(int new_fd = -1) noexcept {
        if (fd_ == new_fd) return;
        if (fd_ >= 0) {
            ::close(fd_);
        }
        fd_ = new_fd;
    };
    int release() noexcept {
        int fd = fd_;
        fd_ = -1;
        return fd;
    };

private:
    int fd_ = -1;
};