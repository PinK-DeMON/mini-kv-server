// Linux POSIX 网络与系统调用
#include <arpa/inet.h>    // ::inet_ntop, INET_ADDRSTRLEN
#include <netinet/in.h>   // sockaddr_in, INADDR_ANY, ::htons, ::htonl, ::ntohs, IPPROTO_TCP
#include <netinet/tcp.h>  // TCP_NODELAY
#include <sys/socket.h>   // ::socket, ::setsockopt, ::bind, ::listen, ::accept4, SOCK_NONBLOCK, SOCK_CLOEXEC
#include <unistd.h>       // ::read, ::write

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

#include "fd_guard.hpp"   // Day 3 实现的 RAII fd 封装

FdGuard create_listen_socket(std::uint16_t port) {
    // 阶段 1：向内核申请 IPv4 TCP 套接字，立即交由 FdGuard RAII 托管
    // SOCK_CLOEXEC 防止未来 fork/exec 子进程误继承泄漏该 fd
    FdGuard listen_fd(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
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
            sent += static_cast<size_t>(n);
        }
        // 发生错误
        else if (n < 0) {
            // 被系统信号中断，立即重试
            if (errno == EINTR) continue;
            // 内核发送缓冲区暂时满，短暂让出 CPU 再试
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
            std::cerr << "Write error: " << std::strerror(errno) << '\n';
            return false;
        }
    }
    return true;
}

void handle_client(FdGuard conn_fd, const sockaddr_in& client_addr) {
    int opt = 1;
    if (::setsockopt(conn_fd.get(), IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt)) < 0) {
        std::perror("setsockopt TCP_NODELAY");
        return;
    }

    char ip_buf[INET_ADDRSTRLEN]{};
    ::inet_ntop(AF_INET, &client_addr.sin_addr, ip_buf, sizeof(ip_buf));
    std::uint16_t port = ::ntohs(client_addr.sin_port);
    std::cout << "Client connected: " << ip_buf << ":" << port
              << " (fd=" << conn_fd.get() << ")\n";
    
    char buf[4096];
    while (true) {
        ssize_t n = ::read(conn_fd.get(), buf, sizeof(buf));
        // 成功读取到了数据
        if (n > 0) {
            // 把接收到的字节原样返回给发送方，如果失败就退出
            if (!write_all(conn_fd.get(), buf, static_cast<size_t>(n))) break;
        }
        // 收到 EOF
        else if (n == 0) {
            std::cout << "Client disconnected: " << ip_buf << ":" << port << '\n';
            break;
        }
        // 发生错误（收到 -1）
        else {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                // 内核接收缓冲当前为空
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
            std::cerr << "read error: " << std::strerror(errno) << '\n';
            break;
        }
    }
}

int main(int argc, char* argv[]) {
    ::signal(SIGPIPE, SIG_IGN);

    std::uint16_t port = 8888;
    // 如果传入了超过 1 个参数，就说明启动时带上了用户指定的端口号，
    // argv[0] 存的是路径，argv[1] 存的才是指定的参数（端口号）
    if (argc > 1) {
        port = static_cast<uint16_t>(std::stoi(argv[1]));
    }

    FdGuard listen_fd = create_listen_socket(port);
    if (!listen_fd.valid()) return 1;

    while (true) {
        sockaddr_in client_addr{};
        socklen_t client_len = sizeof(client_addr);
        int raw_fd = ::accept4(listen_fd.get(), 
                               reinterpret_cast<sockaddr*>(&client_addr), 
                               &client_len,
                               SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (raw_fd < 0) {
            if (errno == EINTR) continue;
            std::perror("accept4");
            continue;
        }
        handle_client(FdGuard(raw_fd), client_addr);
    }
}