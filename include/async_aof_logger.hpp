#pragma once
#include <vector>
#include <utility>
#include <cstdint>
#include <cerrno>        // errno
#include <fcntl.h>       // ::open, O_* flags
#include <system_error>  // std::system_error
#include <unistd.h>      // ::read, ::write, ::fsync, ::ftruncate, ::lseek, ::close
#include <string_view>
#include <string>
#include <mutex>
#include <thread>
#include <memory>
#include <cstring>
#include <iostream>
#include <optional>
#include <limits>
#include <stdexcept>
#include <condition_variable>
#include <sys/stat.h>
#include <exception>
#include <array>
#include <chrono>

#include "fd_guard.hpp"

enum class FsyncPolicy {
    kAlways,
    kEverySec,
    kNo,
};

class AsyncAofLogger {
public:
    explicit AsyncAofLogger(std::string path, 
                            FsyncPolicy policy = FsyncPolicy::kEverySec, 
                            std::size_t flush_threshold = 64 * 1024, 
                            std::chrono::milliseconds flush_interval = std::chrono::milliseconds(1000))
         : path_(std::move(path)), 
           policy_(policy),
           flush_threshold_(flush_threshold),
           flush_interval_(flush_interval),
           stopped_(false) {
        if (flush_threshold == 0) {
            throw std::invalid_argument("Flush threshold must be greater than 0!");
        }

        int raw_fd = ::open(path_.c_str(), O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        if (raw_fd < 0) {
            throw std::system_error(errno, std::generic_category(), "Open failed: " + path_);
        }
        fd_ = FdGuard(raw_fd);

        current_buffer_.reserve(flush_threshold);

        if (policy_ != FsyncPolicy::kAlways) {
            next_buffer_.reserve(flush_threshold);
            buffers_.reserve(16);
            bg_thread_ = std::thread(&AsyncAofLogger::flush_loop, this);
        }
    }

    AsyncAofLogger(const AsyncAofLogger&) = delete;
    AsyncAofLogger& operator=(const AsyncAofLogger&) = delete;
    AsyncAofLogger(AsyncAofLogger&&) = delete;
    AsyncAofLogger& operator=(AsyncAofLogger&&) = delete;

    bool has_error() const noexcept {
        return failed_.load(std::memory_order_acquire);
    }

    bool append(std::string_view data) {
        if (data.empty()) {
            return true;
        }
        if (data.size() > std::numeric_limits<std::uint32_t>::max()) {
            throw std::invalid_argument("Data is too large!");
        }

        const std::uint32_t len = static_cast<std::uint32_t>(data.size());
        std::array<char, sizeof(std::uint32_t)> len_char{};
        std::memcpy(len_char.data(), &len, sizeof(len));

        std::lock_guard<std::mutex> lock(mtx_);
        if (stopped_ || failed_.load(std::memory_order_relaxed)) {
            return false;
        }

        current_buffer_.insert(current_buffer_.end(), len_char.begin(), len_char.end());
        current_buffer_.insert(current_buffer_.end(), data.begin(), data.end());

        if (policy_ == FsyncPolicy::kAlways) {
            try {
                write_all(current_buffer_.data(), current_buffer_.size());
                fsync_fd();
            } catch (...) {
                current_buffer_.clear();
                stopped_ = true;
                bg_error_ = std::current_exception();
                failed_.store(true, std::memory_order_release);
                return false;
            }
            current_buffer_.clear();
            return true;
        }

        if (current_buffer_.size() >= flush_threshold_) {
            buffers_.push_back(std::move(current_buffer_));
            if (next_buffer_.capacity() > 0) {
                current_buffer_ = std::move(next_buffer_);
            } else {
                current_buffer_.clear();
                current_buffer_.reserve(flush_threshold_);
            }
            cv_.notify_one();
        }
        return true;
    }

    // Replay all valid records from the AOF file and truncate incomplete tail on partial write.
    // Must be called before issuing concurrent append() calls.
    template <typename Callback>
    std::size_t recover(Callback&& cb) {
        std::lock_guard<std::mutex> lock(mtx_);
        struct stat st{};
        if (::fstat(fd_.get(), &st) != 0) {
            throw std::system_error(errno, std::system_category(), "::fstat(): Failed to read metadata of the specified file.");
        }

        std::size_t size = static_cast<std::size_t>(st.st_size); // total size of the AOF
        std::size_t count_bytes = 0;
        std::size_t count_lines = 0;
        std::vector<char> buf{};

        auto truncate_and_sync_AOF = [&]() {
            while (::ftruncate(fd_.get(), static_cast<off_t>(count_bytes)) < 0) {
                if (errno == EINTR) continue;
                throw std::system_error(errno, std::system_category(), "::ftruncate(): Failed to truncate the file.");
            }
            fsync_fd();
        };

        while (count_bytes < size) {
            std::array<char, sizeof(std::uint32_t)> prefix{};
            if (read_exact_at(prefix.data(), 4, count_bytes)) {
                std::uint32_t num = 0;
                std::memcpy(&num, prefix.data(), 4);
                if (num > 0) {
                    count_bytes += 4;
                    if (num <= size - count_bytes) { // successfully parses the data
                        buf.resize(num);
                        // 保证读取指定数量（前缀码 num）的字节到 buf 里面
                        if (!read_exact_at(buf.data(), num, count_bytes)) {
                            count_bytes -= 4;
                            truncate_and_sync_AOF();

                            std::cerr << "WARNING: AOF (path: " << path_ << ") is truncated to " << count_bytes 
                                    << " bytes because unknown error happens while reading the AOF file.\n";
                            break;
                        }
                        cb(std::string_view(buf.data(), num));
                        count_bytes += num;
                        count_lines++;
                    } else { // length of data exceeds the limitation
                        count_bytes -= 4;
                        truncate_and_sync_AOF();

                        std::cerr << "WARNING: AOF (path: " << path_ << ") is truncated to " << count_bytes 
                                  << " bytes because the length of data exceeds the limitation.\n";
                        break;
                    }
                } else {
                    truncate_and_sync_AOF();

                    std::cerr << "WARNING: AOF (path: " << path_ << ") is truncated to " << count_bytes 
                              << " bytes because the length argument is invalid.\n";
                    break;
                }
            } else {
                truncate_and_sync_AOF();

                std::cerr << "WARNING: AOF (path: " << path_ << ") is truncated to " << count_bytes 
                          << " bytes because the end of file is broken.\n";
                break;
            }
        }
        return count_lines;
    }

    // Idempotently stop the background flusher and drain all buffered records to disk.
    void stop() {
        {
            std::lock_guard<std::mutex> lock(mtx_);
            stopped_ = true;
        }
        
        cv_.notify_all();

        if (bg_thread_.joinable()) {
            bg_thread_.join();
        }

        std::exception_ptr error;
        {
            std::lock_guard<std::mutex> lock(mtx_);
            error = bg_error_;
        }

        if (error != nullptr) {
            std::rethrow_exception(error);
        }
    }

    // Destructor never throws; ensures graceful drain and thread join.
    ~AsyncAofLogger() noexcept {
        try {
            stop();
        } catch(const std::exception& e) {
            std::cerr << "[AsyncAofLogger] Error during shutdown: " << e.what() << '\n';
        } catch(...) {
            std::cerr << "[AsyncAofLogger] Unknown error during shutdown.\n";
        }
    }

private:
    std::string path_;							// AOF 日志文件的路径
    FsyncPolicy policy_;						// 写回策略
    const std::size_t flush_threshold_;			// 强制刷盘的缓冲区阈值
    std::chrono::milliseconds flush_interval_;	// 刷盘间隔时间
    bool stopped_ = false;						// 停机标志位
    std::atomic<bool> failed_{false};           // AOF 失败标记
    FdGuard fd_;								// 用 RAII 托管文件描述符
    std::mutex mtx_;							// 全局互斥锁
    std::condition_variable cv_;				// 条件变量，用于唤醒后台子线程
    std::vector<char> current_buffer_;			// 双缓冲其一
    std::vector<char> next_buffer_;				// 双缓冲其二
    std::vector<std::vector<char>> buffers_;	// 存储将要写回硬盘的缓冲区
    std::thread bg_thread_;						// 后台刷盘线程，将缓冲区内容写回硬盘
    std::exception_ptr bg_error_;               // 刷盘异常指针

    // Stateless pread loop that handles EINTR and short reads without changing fd offset.
    bool read_exact_at(char* buf, std::size_t size, std::uint64_t offset) const {
        std::size_t count = 0;
        while (count < size) {
            ssize_t n = ::pread(fd_.get(), buf + count, size - count, static_cast<off_t>(offset + count));
            if (n > 0) { 
                count += static_cast<std::size_t>(n);
            } else if (n == 0) {
                return false;
            } else {
                if (errno == EINTR) continue;
                throw std::system_error(errno, std::system_category(), "::pread(): Failed to read the specified file.");
            }
        }
        return true;
    }

    void write_all(const char* data, std::size_t size) {
        std::size_t count = 0;
        while (count < size) {
            ssize_t n = ::write(fd_.get(), data + count, size - count);
            if (n > 0) {
                count += static_cast<std::size_t>(n);
            } else if (n == 0) {
                throw std::runtime_error("System call ::write() returns 0!");
            } else {
                if (errno == EINTR) {
                    continue;
                } else {
                    throw std::system_error(errno, std::system_category(), "::write(): Failed to write into kernal page cache.");
                }
            }
        }
    }

    void fsync_fd() {
        while (::fsync(fd_.get()) < 0) {
            if (errno == EINTR) continue;
            throw std::system_error(errno, std::system_category(), "::fsync(): Failed to write into harddisk.");
        }
    }

    // Background double-buffered flusher loop (runs only when policy_ != kAlways).
    void flush_loop() {
        std::vector<std::vector<char>> buffers_to_write;
        std::vector<char> first_buffer;
        std::vector<char> second_buffer;
        auto last_fsync = std::chrono::steady_clock::now();
        bool running = true;
        bool last_written = false;

        try {
            buffers_to_write.reserve(16);
            first_buffer.reserve(flush_threshold_);
            second_buffer.reserve(flush_threshold_);
            while (running) {
                {
                    std::unique_lock<std::mutex> lock(mtx_);
                    cv_.wait_for(lock, flush_interval_, [&] {
                        return stopped_ || !buffers_.empty();
                    });
                    if (stopped_) running = false;

                    if (!current_buffer_.empty()) {
                        buffers_.push_back(std::move(current_buffer_));
                        current_buffer_ = std::move(first_buffer);
                    }

                    if (next_buffer_.capacity() == 0) {
                        next_buffer_ = std::move(second_buffer);
                    }

                    std::swap(buffers_, buffers_to_write);
                }

                // execute writing(buffer -> kernel)
                for (const auto& it : buffers_to_write) {
                    write_all(it.data(), it.size());
                }

                if (!buffers_to_write.empty()) last_written = true;

                auto reclaim = [&buffers_to_write, this](std::vector<char>& buf) {
                    if (buf.capacity() == 0 && !buffers_to_write.empty()) {
                        buf = std::move(buffers_to_write.back());
                        buffers_to_write.pop_back();
                    }
                    if (buf.capacity() == 0) {
                        buf.reserve(flush_threshold_);
                    } else if (buf.capacity() >= 4 * flush_threshold_) {
                        buf = std::vector<char>{};
                        buf.reserve(flush_threshold_);
                    } else {
                        buf.clear();
                    }
                };

                reclaim(first_buffer);
                reclaim(second_buffer);
                buffers_to_write.clear();

                // execute flushing(kernel -> hard disk)
                auto now = std::chrono::steady_clock::now();
                if (policy_ == FsyncPolicy::kEverySec 
                    && last_written
                    && (!running || now - last_fsync >= flush_interval_)) {
                    fsync_fd();
                    last_written = false;
                    last_fsync = now;
                }
            }
        } catch(const std::exception& e) {
            std::cerr << "[AsyncAofLogger] Exception: " << e.what() << " occurs while flushing.\n";
            std::lock_guard<std::mutex> lock(mtx_);
            current_buffer_.clear();
            stopped_ = true;
            bg_error_ = std::current_exception();
            failed_.store(true, std::memory_order_release);
        } catch(...) {
            std::cerr << "[AsyncAofLogger] Unknown error occurs while flushing.\n";
            std::lock_guard<std::mutex> lock(mtx_);
            current_buffer_.clear();
            stopped_ = true;
            bg_error_ = std::current_exception();
            failed_.store(true, std::memory_order_release);
        }
    }
};