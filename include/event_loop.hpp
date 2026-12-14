#pragma once

#include <arpa/inet.h>    // ::inet_ntop, INET_ADDRSTRLEN
#include <netinet/in.h>   // sockaddr_in, INADDR_ANY, ::htons, ::htonl, ::ntohs, IPPROTO_TCP
#include <netinet/tcp.h>  // TCP_NODELAY
#include <sys/socket.h>   // ::socket, ::setsockopt, ::bind, ::listen, ::accept4, SOCK_NONBLOCK, SOCK_CLOEXEC
#include <unistd.h>       // ::read, ::write
#include <sys/epoll.h>
#include <sys/timerfd.h>
#include <stdexcept>
#include <chrono>
#include <cerrno>
#include <cstdint>
#include <string_view>
#include <utility>
#include <unordered_map>
#include <vector>
#include <string>
#include <iostream>
#include <atomic>

#include "fd_guard.hpp"
#include "sharded_lru_cache.hpp"
#include "resp_parser.hpp"
#include "command_dispatcher.hpp"
#include "connection.hpp"

struct EventLoopConfig {
    std::uint16_t port = 6379;              // 监听端口
    bool reuse_port = true;                 // 是否开启 SO_REUSEPORT
    bool tcp_nodelay = true;                // 是否开启 TCP_NODELAY
    std::chrono::seconds idle_timeout{60};  // 空闲连接超时阈值，设为 0 表示关闭踢除
    std::size_t ttl_sample_size = 20;       // 每秒触发的定期过期采样数量
};


class EventLoop {
public:
    explicit EventLoop(ShardedLRUCache& cache, EventLoopConfig cfg = {}, AsyncAofLogger* aof = nullptr) 
        : cache_(cache), 
          cfg_(cfg), 
          dispatcher_(cache, aof), 
          active_events_(1024) {

        listen_fd_ = create_listen_socket();

        FdGuard epfd(::epoll_create1(EPOLL_CLOEXEC));
        if (!epfd.valid()) {
            throw std::runtime_error("Failed to create epfd");
        }

        struct epoll_event ev{};
        ev.events = EPOLLIN;
        ev.data.fd = listen_fd_.get();
        if (::epoll_ctl(epfd.get(), EPOLL_CTL_ADD, listen_fd_.get(), &ev) == -1) {
            throw std::runtime_error("Failed to add listenfd to epoll events");
        }
        epfd_ = std::move(epfd);

        timer_fd_ = create_timer_fd();

        args_.reserve(8);
        connections_.reserve(1024);
        reply_buf_.reserve(4096);
    }

    EventLoop(const EventLoop&) = delete;
    EventLoop& operator=(const EventLoop&) = delete;
    EventLoop(EventLoop&&) = delete;
    EventLoop& operator=(EventLoop&&) = delete;

    std::size_t get_connection_count() const {
        return accepted_count_;
    }

    void stop() noexcept {
        stop_requested_.store(true, std::memory_order_release);
    }

    void run() {
        while(!stop_requested_.load(std::memory_order_acquire)) {
            int num = ::epoll_wait(epfd_.get(), active_events_.data(), static_cast<int>(active_events_.size()), 500);

            if (num < 0) {
                if (errno == EINTR) continue;
                std::perror("epoll_wait");
                break;
            }
            if (num == 0) continue;

            for (int i = 0; i < num; ++i) {
                int fd = active_events_[i].data.fd;
                if (fd == listen_fd_.get()) handle_accept();
                else if (fd == timer_fd_.get()) handle_timer();
                else {
                    auto ev = active_events_[i].events;
                    if ((ev & EPOLLERR) || ((ev & EPOLLHUP) && !(ev & EPOLLIN))) {
                        close_connection(fd);
                        continue;
                    }
                    bool alive = true;
                    if (ev & EPOLLIN) {
                        alive = handle_read(fd);
                    }
                    if (alive && (ev & EPOLLOUT)) handle_write(fd);
                }
            }

            if (static_cast<std::size_t>(num) == active_events_.size() && static_cast<std::size_t>(num) < 65536) {
                active_events_.resize(active_events_.size() * 2);
            }
        }
    }

private:
    ShardedLRUCache& cache_;                            // 引用全局分片缓存
    EventLoopConfig cfg_;                               // 配置
    CommandDispatcher dispatcher_;                      // 分发器

    FdGuard epfd_;
    FdGuard listen_fd_;                                 // 监听文件描述符
    FdGuard timer_fd_;                                  // 计时器文件描述符

    std::unordered_map<int, Connection> connections_;   // 文件描述符到 Connection 对象的映射
    std::vector<std::string_view> args_;
    std::string reply_buf_;
    std::vector<epoll_event> active_events_;            // 活跃事件数组
    std::atomic<bool> stop_requested_{false};                  // 运行标志
    std::size_t accepted_count_{0};                     // 当前 Loop 已接入的连接数量

    FdGuard create_listen_socket() {
        FdGuard listen_fd(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
        if (!listen_fd.valid()) throw std::runtime_error("Failed to create listen_fd");

        int opt = 1;
        // set SO_REUSEADDR
        if (::setsockopt(listen_fd.get(), SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) == -1) {
            throw std::runtime_error("Failed to set socket options: SO_REUSEADDR");
        }
        // set SO_REUSEPORT
        if (cfg_.reuse_port) {
            if (::setsockopt(listen_fd.get(), SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt)) == -1) {
                throw std::runtime_error("Failed to set socket options: SO_REUSEPORT");
            }
        }

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = ::htonl(INADDR_ANY);
        addr.sin_port = ::htons(cfg_.port);
        if (::bind(listen_fd.get(), reinterpret_cast<const sockaddr*>(&addr), static_cast<socklen_t>(sizeof(addr))) == -1) {
            throw std::runtime_error("Failed to bind socket to addr");
        }

        if (::listen(listen_fd.get(), SOMAXCONN) == -1) {
            throw std::runtime_error("Failed to listen");
        }
        return listen_fd;
    }

    FdGuard create_timer_fd() {
        FdGuard timer_fd(::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC));
        if (!timer_fd.valid()) {
            throw std::runtime_error("Failed to create timerfd");
        }

        struct itimerspec its{};
        its.it_value.tv_sec = 1;     // 首次到期延迟（1 秒后）
        its.it_value.tv_nsec = 0;
        its.it_interval.tv_sec = 1;  // 后续周期触发间隔（每隔 1 秒）
        its.it_interval.tv_nsec = 0;
        if (::timerfd_settime(timer_fd.get(), 0, &its, nullptr) == -1) {
            throw std::runtime_error("Failed to set up timerfd");
        }

        struct epoll_event ev{};
        ev.events = EPOLLIN;
        ev.data.fd = timer_fd.get();
        if (::epoll_ctl(epfd_.get(), EPOLL_CTL_ADD, timer_fd.get(), &ev) == -1) {
            throw std::runtime_error("Failed to add timerfd to epoll events");
        }

        return timer_fd;
    }
    
    // 把指定连接的事件更新为 new_events
    bool update_events(Connection& conn, std::uint32_t new_events) {
        if (conn.events() == new_events) return true;
        struct epoll_event ev{};
        ev.events = new_events;
        ev.data.fd = conn.fd();
        if (::epoll_ctl(epfd_.get(), EPOLL_CTL_MOD, conn.fd(), &ev) == -1) {
            return false;
        }
        conn.set_events(new_events);
        return true;
    }

    void close_connection(int fd) {
        if (connections_.find(fd) == connections_.end()) return;
        if (::epoll_ctl(epfd_.get(), EPOLL_CTL_DEL, fd, nullptr) == -1) {
            std::perror("EPOLL_CTL_DEL");
        }
        connections_.erase(fd);
    }

    void handle_accept() {
        while (true) {
            struct sockaddr_in client_addr{};
            socklen_t client_len = sizeof(sockaddr_in);
            int raw_fd = ::accept4(listen_fd_.get(), 
                                reinterpret_cast<sockaddr*>(&client_addr), 
                                &client_len, 
                                SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (raw_fd < 0) {
                if (errno == EINTR || errno == ECONNABORTED) continue;
                break;
            }
            FdGuard conn_fd(raw_fd);

            int opt = 1;
            if (cfg_.tcp_nodelay) {
                if (::setsockopt(raw_fd, IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt)) == -1) {
                    continue;
                }
            }
            
            // char ip[INET_ADDRSTRLEN]{};
            // ::inet_ntop(AF_INET, &client_addr.sin_addr, ip, sizeof(ip));
            // std::uint16_t client_port = ::ntohs(client_addr.sin_port);
            // std::cout << "Client connected: " 
            //         << ip 
            //         << ":" 
            //         << client_port
            //         << " (fd=" << raw_fd << ")\n";

            struct epoll_event ev{};
            ev.events = EPOLLIN;
            ev.data.fd = raw_fd;
            if (::epoll_ctl(epfd_.get(), EPOLL_CTL_ADD, raw_fd, &ev) == -1) {
                continue;
            }
            connections_.emplace(raw_fd, Connection(std::move(conn_fd)));
            accepted_count_++;
        }
    }

    // 返回 bool 表示连接读完后是否依然存活
    bool handle_read(int fd) {
        auto it = connections_.find(fd);
        if (it == connections_.end()) return false;
        Connection& conn = it->second;

        int saved_errno = 0;
        ssize_t n = conn.read_buf().read_fd(fd, saved_errno); // 把指定文件中的内容读取到缓冲区对象中
        if (n == 0) {
            close_connection(fd);
            return false;
        }
        if (n < 0) {
            if (saved_errno == EAGAIN || saved_errno == EWOULDBLOCK) {
                return true;
            }
            close_connection(fd);
            return false;
        }

        conn.touch(std::chrono::steady_clock::now());
        reply_buf_.clear();

        constexpr std::size_t kMaxReplyBytes = 4 * 1024 * 1024;
        while (true) {
            // 解析缓冲区内容，结果存入 std::vector<<std::string_view>> args_ 中
            auto parse_result = RespParser::parse(conn.read_buf().readable_view(), args_);
            if (parse_result.status == ParseStatus::NeedMore) {
                break;
            } else if (parse_result.status == ParseStatus::Failure) {
                close_connection(fd);
                return false;
            }
            // 成功解析
            dispatcher_.dispatch(args_, reply_buf_);
            // 关闭超大缓冲恶意连接
            if (conn.write_buf().readable_bytes() + reply_buf_.size() > kMaxReplyBytes) {
                std::string().swap(reply_buf_);
                reply_buf_.reserve(4096);
                close_connection(fd);
                return false;
            }
            args_.clear();
            conn.read_buf().retrieve(parse_result.consumed);
        }

        auto write_status = conn.send_or_queue(reply_buf_);
        switch (write_status) {
            case WriteStatus::kError:
                close_connection(fd);
                return false;
                break;
                
            case WriteStatus::kNeedEpollOut:
                if (!update_events(conn, EPOLLIN | EPOLLOUT)) {
                    close_connection(fd);
                    return false;
                }
                break;

            case WriteStatus::kDone:
                if (!update_events(conn, EPOLLIN)) {
                    close_connection(fd);
                    return false;
                }
                break;

            default:
                break;
        }
        return true;
    }

    void handle_write(int fd) {
        auto it = connections_.find(fd);
        if (it == connections_.end()) return;
        Connection& conn = it->second;

        auto write_status = conn.flush_write_buf();
        switch (write_status) {
            case WriteStatus::kError:
                close_connection(fd);
                break;
                
            case WriteStatus::kNeedEpollOut:
                if (!update_events(conn, EPOLLIN | EPOLLOUT)) {
                    close_connection(fd);
                    return;
                }
                conn.touch(std::chrono::steady_clock::now());
                break;

            case WriteStatus::kDone:
                if (!update_events(conn, EPOLLIN)) {
                    close_connection(fd);
                    return;
                }
                conn.touch(std::chrono::steady_clock::now());
                break;

            default:
                break;
        }
    }

    void handle_timer() {
        std::uint64_t expirations = 0;
        ssize_t n = ::read(timer_fd_.get(), &expirations, sizeof(expirations));
        while (n < 0 && errno == EINTR) {
            n = ::read(timer_fd_.get(), &expirations, sizeof(expirations));
        }
        if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
            std::perror("read timerfd");
        }

        auto now = std::chrono::steady_clock::now();
        std::vector<int> expired_fd{};
        if (cfg_.idle_timeout.count() > 0) {
            for (const auto& [fd, conn] : connections_) {
                if (now - conn.last_active() > cfg_.idle_timeout) {
                    expired_fd.push_back(fd);
                }
            }
            for (auto it : expired_fd) close_connection(it);
        }
        if (cfg_.ttl_sample_size > 0) {
            cache_.evict_expired_sample(cfg_.ttl_sample_size);
        }
    }
};