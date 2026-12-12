#pragma once

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <sys/uio.h>
#include <vector>

class Buffer {
public:
    explicit Buffer(std::size_t size = 4096, std::size_t max_size = 1024 * 1024)
        : buf_(size), read_idx_(0), write_idx_(0), max_size_(max_size) {
        if (size == 0 || max_size == 0) {
            throw std::invalid_argument("Buffer size and max_size must be greater than 0");
        }
        if (max_size < size) {
            throw std::invalid_argument("Buffer max_size must be >= initial size");
        }
    }

    // Readable range: [read_idx_, write_idx_)
    std::size_t readable_bytes() const noexcept {
        return write_idx_ - read_idx_;
    }

    std::size_t writable_bytes() const noexcept {
        return buf_.size() - write_idx_;
    }

    std::size_t prependable_bytes() const noexcept {
        return read_idx_;
    }

    std::string_view readable_view() const noexcept {
        std::size_t len = readable_bytes();
        if (len == 0) {
            return {};
        }
        return std::string_view(buf_.data() + read_idx_, len);
    }

    void retrieve(std::size_t num) {
        if (num > readable_bytes()) {
            std::cerr << "[Buffer] invalid retrieve length\n";
            return;
        }
        if (num == readable_bytes()) {
            retrieve_all();
            return;
        }
        read_idx_ += num;
    }

    void retrieve_all() noexcept {
        read_idx_ = 0;
        write_idx_ = 0;
    }

    bool append(std::string_view sv) {
        if (sv.empty()) {
            return true;
        }

        const std::size_t curr_len = readable_bytes();
        if (curr_len > max_size_ || sv.size() > max_size_ - curr_len) {
            return false;
        }

        if (writable_bytes() < sv.size()) {
            if (curr_len > 0 && read_idx_ > 0) {
                std::memmove(buf_.data(), buf_.data() + read_idx_, curr_len);
            }
            read_idx_ = 0;
            write_idx_ = curr_len;

            const std::size_t needed = curr_len + sv.size();
            if (needed > buf_.size()) {
                std::size_t new_size = buf_.size();
                while (new_size < needed) {
                    new_size = (new_size > max_size_ / 2) ? max_size_ : new_size * 2;
                }
                buf_.resize(new_size);
            }
        }

        std::memcpy(buf_.data() + write_idx_, sv.data(), sv.size());
        write_idx_ += sv.size();
        return true;
    }

    ssize_t read_fd(int fd, int& saved_errno) {
        saved_errno = 0;
        char extra_buf[65536];
        const std::size_t writable = writable_bytes();

        struct iovec vec[2];
        vec[0].iov_base = buf_.data() + write_idx_;
        vec[0].iov_len = writable;
        vec[1].iov_base = extra_buf;
        vec[1].iov_len = sizeof(extra_buf);

        ssize_t n = ::readv(fd, vec, 2);
        while (n < 0) {
            if (errno == EINTR) {
                n = ::readv(fd, vec, 2);
                continue;
            }
            saved_errno = errno;
            return -1;
        }

        if (n == 0) {
            return 0;
        }

        const std::size_t bytes = static_cast<std::size_t>(n);
        if (bytes <= writable) {
            write_idx_ += bytes;
            return n;
        }

        write_idx_ = buf_.size();
        if (!append(std::string_view(extra_buf, bytes - writable))) {
            saved_errno = ENOBUFS;
            return -1;
        }
        return n;
    }

private:
    std::vector<char> buf_;
    std::size_t read_idx_;
    std::size_t write_idx_;
    std::size_t max_size_;
};