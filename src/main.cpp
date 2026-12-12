#include <chrono>
#include <csignal>
#include <cstdint>
#include <exception>
#include <iostream>
#include <string>
#include <memory>
#include <vector>
#include <thread>
#include <atomic>

#include "event_loop.hpp"
#include "sharded_lru_cache.hpp"

namespace {

std::atomic<bool> g_stop_requested{false};
static_assert(std::atomic<bool>::is_always_lock_free,
            "Signal flag must be lock-free to be async-signal-safe");

void handle_stop_signal(int /*signum*/) {
    g_stop_requested.store(true, std::memory_order_relaxed);
}

}

int main(int argc, char* argv[]) {
    ::signal(SIGPIPE, SIG_IGN);
    if ((argc & 1) == 0) {
        std::cerr << "Argument number is incorrect\n";
        return 1;
    }

    struct sigaction sa{};
    sa.sa_handler = handle_stop_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;  // 不设 SA_RESTART，允许阻塞系统调用被信号打断返回 EINTR
    ::sigaction(SIGINT, &sa, nullptr);
    ::sigaction(SIGTERM, &sa, nullptr);

    try {
        EventLoopConfig cfg{};
        int threads_num = 1;

        // 解析参数
        for (int i = 1; i < argc; i += 2) {
            std::string_view arg(argv[i]);
            if (arg == "--port") {
                int raw_port = std::stoi(argv[i + 1]);
                if (raw_port < 1 || raw_port > 65535) {
                    std::cerr << "Usage: " << argv[0] << " [port(1-65535)] [idle_timeout_sec(>=0)]\n";
                    return 1;
                }
                cfg.port = static_cast<std::uint16_t>(raw_port);
            } else if (arg == "--threads") {
                int n = std::stoi(argv[i + 1]);
                if (n < 1 || n > 64) {
                    std::cerr << "Number of threads must be greater than 0\n";
                    return 1;
                }
                threads_num = n;
            } else if (arg == "--idle-timeout") {
                int raw_timeout = std::stoi(argv[i + 1]);
                if (raw_timeout < 0) {
                    std::cerr << "idle_timeout_sec must be >= 0\n";
                    return 1;
                }
                cfg.idle_timeout = std::chrono::seconds(raw_timeout);                
            } else {
                std::cerr << "Invalid argument\n";
                return 1;
            }
        }

        constexpr std::size_t kCapacity = 100000;
        constexpr std::size_t kShards = 32;
        ShardedLRUCache cache(kCapacity, kShards);

        std::vector<std::thread> threads{};
        threads.reserve(threads_num);

        std::vector<std::unique_ptr<EventLoop>> loop_ptrs{};
        for (int i = 0; i < threads_num; ++i) {
            loop_ptrs.emplace_back(std::make_unique<EventLoop>(cache, cfg));
        }

        for (int i = 0; i < threads_num; ++i) {
            EventLoop* ptr = loop_ptrs[i].get();
            threads.emplace_back(std::thread([ptr]() {
                ptr->run();
            }));
        }

        while (!g_stop_requested.load(std::memory_order_relaxed)) {
            ::std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }

        std::vector<std::size_t> accept_counts{};
        for (int i = 0; i < threads_num; ++i) {
            loop_ptrs[i]->stop();
        }
        for (int i = 0; i < threads_num; ++i) {
            threads[i].join();
        }
        for (int i = 0; i < threads_num; ++i) {
            accept_counts.push_back(loop_ptrs[i]->get_connection_count());
        }

        for (int i = 0; i < threads_num; ++i) {
            std::cout << "Thread " << i << " accepted " << accept_counts[i] << " connections.\n";
        }
    } catch (const std::exception& e) {
        std::cerr << "[mini_kv_server] Fatal: " << e.what() << '\n';
        return 1;
    }

    return 0;
}