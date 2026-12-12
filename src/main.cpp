#include <chrono>
#include <csignal>
#include <cstdint>
#include <exception>
#include <iostream>
#include <string>

#include "event_loop.hpp"
#include "sharded_lru_cache.hpp"

int main(int argc, char* argv[]) {
    ::signal(SIGPIPE, SIG_IGN);

    try {
        EventLoopConfig cfg{};
        if (argc > 1) {
            int raw_port = std::stoi(argv[1]);
            if (raw_port < 1 || raw_port > 65535) {
                std::cerr << "Usage: " << argv[0] << " [port(1-65535)] [idle_timeout_sec(>=0)]\n";
                return 1;
            }
            cfg.port = static_cast<std::uint16_t>(raw_port);
        }
        if (argc > 2) {
            int raw_timeout = std::stoi(argv[2]);
            if (raw_timeout < 0) {
                std::cerr << "idle_timeout_sec must be >= 0\n";
                return 1;
            }
            cfg.idle_timeout = std::chrono::seconds(raw_timeout);
        }

        constexpr std::size_t kCapacity = 100000;
        constexpr std::size_t kShards = 32;
        ShardedLRUCache cache(kCapacity, kShards);
        EventLoop loop(cache, cfg);

        std::cout << "[mini_kv_server] Listening on 0.0.0.0:" << cfg.port
                  << " (shards=" << kShards
                  << ", capacity=" << kCapacity
                  << ", idle_timeout=" << cfg.idle_timeout.count() << "s)\n";
        loop.run();
    } catch (const std::exception& e) {
        std::cerr << "[mini_kv_server] Fatal: " << e.what() << '\n';
        return 1;
    }

    return 0;
}