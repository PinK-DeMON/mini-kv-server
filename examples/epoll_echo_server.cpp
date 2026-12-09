// Linux POSIX 网络与系统调用
#include <arpa/inet.h>    // ::inet_ntop, INET_ADDRSTRLEN
#include <netinet/in.h>   // sockaddr_in, INADDR_ANY, ::htons, ::htonl, ::ntohs, IPPROTO_TCP
#include <netinet/tcp.h>  // TCP_NODELAY
#include <sys/socket.h>   // ::socket, ::setsockopt, ::bind, ::listen, ::accept4, SOCK_NONBLOCK, SOCK_CLOEXEC
#include <unistd.h>       // ::read, ::write
#include <sys/epoll.h>

// C++ 标准库与项目头文件
#include <cerrno>         // errno, EAGAIN, EWOULDBLOCK, EINTR, EPIPE
#include <chrono>
#include <csignal>        // ::signal, SIGPIPE, SIG_IGN
#include <cstddef>        // std::size_t
#include <cstdint>        // std::uint16_t
#include <cstdio>         // std::perror
#include <cstring>        // std::strerror
#include <iostream>
#include <string>
#include <thread>         // std::this_thread::sleep_for
#include <unordered_map>

#include "fd_guard.hpp"

FdGuard create_listen_socket(std::uint16_t port) {
    // 阶段 1：向内核申请 IPv4 TCP 套接字，立即交由 FdGuard RAII 托管
    // SOCK_CLOEXEC 防止未来 fork/exec 子进程误继承泄漏该 fd
    FdGuard listen_fd(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    if (!listen_fd.valid()) {
        std::perror("socket");
        return FdGuard{};
    }

    // 阶段 2：在 bind 之前配置套接字选项
    // SO_REUSEADDR：允许立即复用处于 TIME_WAIT 状态的端口，避免重启报 Address already in use
    // SO_REUSEPORT：允许多个套接字绑定同一 IP:Port，由内核按四元组做连接负载均衡
    int opt = 1;
    if (::setsockopt(listen_fd.get(), SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) == -1) {
        std::perror("setsockopt SO_REUSEADDR");
        return FdGuard{};
    }
    if (::setsockopt(listen_fd.get(), SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt)) == -1) {
        std::perror("setsockopt SO_REUSEPORT");
        return FdGuard{};
    }

    // 阶段 3：填充本机监听地址（IPv4 + 全部本机网卡 0.0.0.0 + 指定端口）并绑定到套接字
    sockaddr_in addr{};                         // 零初始化，清空内部填充字节
    addr.sin_family = AF_INET;                  // 地址族设为 IPv4
    addr.sin_addr.s_addr = ::htonl(INADDR_ANY); // 绑定 0.0.0.0，监听本机所有网卡接口（转网络字节序）
    addr.sin_port = ::htons(port);              // 指定本机端口并转为网络字节序（大端）

    if (::bind(listen_fd.get(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) < 0) {
        std::perror("bind");
        return FdGuard{};
    }

    // 阶段 4：将套接字切换为被动监听状态（LISTEN），内核开始维护半连接队列与全连接队列
    if (::listen(listen_fd.get(), SOMAXCONN) < 0) {
        std::perror("listen");
        return FdGuard{};
    }

    return listen_fd;
}

bool write_all(int fd, const char* data, std::size_t len) {
    std::size_t sent = 0;
    while (sent < len) {
        ssize_t n = ::write(fd, data + sent, len - sent);
        // 正常写入
        if (n > 0) {
            sent += static_cast<std::size_t>(n);
        }
        // 发生错误
        else if (n < 0) {
            // 被系统信号中断，立即重试
            if (errno == EINTR) continue;
            // 内核发送缓冲区满，直接退出防止阻塞主线程
            std::cerr << "Write error: " << std::strerror(errno) << '\n';
            return false;
        } else {
            return false;
        }
    }
    return true;
}

bool handle_client(int conn_fd, bool is_ET = false) {
    char buf[4096];
    while (true) {
        ssize_t n = ::read(conn_fd, buf, sizeof(buf));
        // 成功读取到了数据
        if (n > 0) {
            // 把接收到的字节原样返回给发送方，如果失败就退出
            if (!write_all(conn_fd, buf, static_cast<std::size_t>(n))) {
                return false;
            }
        }
        // 收到 EOF
        else if (n == 0) {
            std::cerr << "Client disconnected.\n";
            return false;
        }
        // 发生错误（收到 -1）
        else {
            if (errno == EINTR) {
                continue;
            } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return true;
            }
            std::cerr << "read error: " << std::strerror(errno) << '\n';
            return false;
        }
        if (!is_ET) break;
    }
    return true;
}

int main(int argc, char* argv[]) {
    // 屏蔽全局 SIGPIPE 信号
    ::signal(SIGPIPE, SIG_IGN);

    std::uint16_t port = 8888;
    bool is_ET = false;
    if (argc > 1) {
        if (std::stoi(argv[1]) > 65535 || std::stoi(argv[1]) < 1) {
            throw std::invalid_argument("illegal port");
        }
        port = static_cast<uint16_t>(std::stoi(argv[1]));   // 读取自定义端口号
    }
    if (argc > 2) {
        is_ET = std::stoi(argv[2]) > 0 ? true : false;      // 读取触发模式参数
    }
    
    // 设置哈希表托管活跃中的文件描述符
    std::unordered_map<int, FdGuard> map{};
    map.reserve(1024);

    FdGuard listen_fd = create_listen_socket(port);
    if (!listen_fd.valid()) return 1;
    // map.emplace(listen_fd.get(), std::move(listen_fd)); // listen_fd 不需要专门放到哈希表里托管

    FdGuard epfd(::epoll_create1(EPOLL_CLOEXEC));
    if (epfd.get() == -1) {
        std::perror("epoll_create");
        return 1;
    }

    struct epoll_event ev{};
    ev.events = is_ET ? EPOLLIN | EPOLLET : EPOLLIN;
    ev.data.fd = listen_fd.get();

    if (::epoll_ctl(epfd.get(), EPOLL_CTL_ADD, listen_fd.get(), &ev) == -1) {
        std::perror("epoll_ctl");
        return 1;
    }

    struct epoll_event evs[1024];
    while (true) {
        // 获取等待队列长度
        int num = ::epoll_wait(epfd.get(), &evs[0], 1024, -1);
        if (num < 0) {
            if (errno == EINTR) continue;
            std::perror("epoll_wait");
            return 1;
        }

        // 处理等待队列中的事件
        for (int i = 0; i < num; ++i) {
            int fd = evs[i].data.fd;
            // 监听事件
            if (fd == listen_fd.get()) {
                if (evs[i].events & (EPOLLERR | EPOLLHUP)) {
                    std::cerr << "EPOLL_EVENTS_ERROR\n";
                    return 1;
                }
                while (true) {
                    sockaddr_in client_addr{};
                    socklen_t client_len = sizeof(client_addr);
                    int raw_fd = ::accept4(listen_fd.get(), 
                                        reinterpret_cast<sockaddr*>(&client_addr), 
                                        &client_len,
                                        SOCK_NONBLOCK | SOCK_CLOEXEC);
                    if (raw_fd < 0) {
                        if (errno == EINTR || errno == ECONNABORTED) continue;
                        else if (errno == EWOULDBLOCK || errno == EAGAIN) break;
                        std::perror("accept4");
                        break;
                    }
                    FdGuard conn_fd(raw_fd);
                    
                    int opt = 1;
                    if (::setsockopt(raw_fd, IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt)) < 0) {
                        std::perror("setsockopt TCP_NODELAY");
                        continue;
                    }

                    char ip_buf[INET_ADDRSTRLEN]{};
                    ::inet_ntop(AF_INET, &client_addr.sin_addr, ip_buf, sizeof(ip_buf));
                    std::uint16_t client_port = ::ntohs(client_addr.sin_port);
                    std::cout << "Client connected: " << ip_buf << ":" << client_port
                            << " (fd=" << raw_fd << ")\n";

                    ev.events = is_ET ? EPOLLIN | EPOLLET : EPOLLIN;
                    ev.data.fd = raw_fd;
                    if (::epoll_ctl(epfd.get(), EPOLL_CTL_ADD, raw_fd, &ev) == -1) {
                        std::perror("epoll_ctl");
                        continue;
                    }
                    map.emplace(raw_fd, std::move(conn_fd));
                    if (!is_ET) break;
                }
            }
            // 客户端事件
            else {
                if ((evs[i].events & (EPOLLERR | EPOLLHUP)) || !handle_client(fd, is_ET)) {
                    if (::epoll_ctl(epfd.get(), EPOLL_CTL_DEL, fd, nullptr) == -1) {
                        std::perror("epoll_ctl");
                    }
                    map.erase(fd);
                }
            }
        }
    }
}