#pragma once

#include <chrono>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <cerrno>
#include <cstdint>
#include <string_view>
#include <utility>

#include "fd_guard.hpp"
#include "buffer.hpp"

enum class WriteStatus { 
    kDone, 
    kNeedEpollOut, 
    kError 
};

class Connection {
public:
    explicit Connection(FdGuard fd, std::uint32_t initial_events = EPOLLIN) 
        : fd_(std::move(fd)), 
          read_buf_(4096, 1024 * 1024), 
          write_buf_(4096, 4 * 1024 * 1024), 
          events_(initial_events), 
          last_active_(std::chrono::steady_clock::now()) {}

    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;
    Connection(Connection&&) noexcept = default;
    Connection& operator=(Connection&&) noexcept = default;

    int fd() const noexcept {
        return fd_.get();
    }

    std::uint32_t events() const noexcept {
        return events_;
    }

    void set_events(std::uint32_t events) {
        events_ = events;
    }

    bool has_pending_write() const noexcept {
        return write_buf_.readable_bytes() > 0;
    }

    std::chrono::steady_clock::time_point last_active() const noexcept {
        return last_active_;
    }

    void touch(std::chrono::steady_clock::time_point now) {
        last_active_ = now;
    }

    Buffer& read_buf() {
        return read_buf_;
    }

    Buffer& write_buf() {
        return write_buf_;
    }
    
    WriteStatus send_or_queue(std::string_view data) {
        if (data.empty()) {
            return has_pending_write() ? WriteStatus::kNeedEpollOut : WriteStatus::kDone;
        }
        if (has_pending_write()) {
            if (!write_buf_.append(data)) {
                return WriteStatus::kError;
            }
            return WriteStatus::kNeedEpollOut;
        }
        ssize_t n = ::send(fd_.get(), data.data(), data.size(), MSG_NOSIGNAL);
        while (n < 0) {
            if (errno == EINTR) {
                n = ::send(fd_.get(), data.data(), data.size(), MSG_NOSIGNAL);
                continue;
            } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if (!write_buf_.append(data)) {
                    return WriteStatus::kError;
                }
                return WriteStatus::kNeedEpollOut;
            }
            return WriteStatus::kError;
        }
        if (n == 0) return WriteStatus::kError;
        std::size_t sent = static_cast<std::size_t>(n);
        if (sent < data.size()) {
            if (!write_buf_.append(data.substr(sent, data.size() - sent))) {
                return WriteStatus::kError;
            }
            return WriteStatus::kNeedEpollOut;
        }
        return WriteStatus::kDone;
    }

    WriteStatus flush_write_buf() {
        std::string_view data = write_buf_.readable_view();
        if (data.empty()) return WriteStatus::kDone;
        ssize_t n = ::send(fd_.get(), data.data(), data.size(), MSG_NOSIGNAL);
        while (n < 0) {
            if (errno == EINTR) {
                n = ::send(fd_.get(), data.data(), data.size(), MSG_NOSIGNAL);
                continue;
            } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return WriteStatus::kNeedEpollOut;
            }
            return WriteStatus::kError;
        }
        if (n == 0) return WriteStatus::kError;
        write_buf_.retrieve(static_cast<std::size_t>(n));
        if (write_buf_.readable_bytes() == 0) return WriteStatus::kDone;
        return WriteStatus::kNeedEpollOut;
    }
private:
    FdGuard fd_;
    Buffer read_buf_;
    Buffer write_buf_;
    std::uint32_t events_;
    std::chrono::steady_clock::time_point last_active_;
};