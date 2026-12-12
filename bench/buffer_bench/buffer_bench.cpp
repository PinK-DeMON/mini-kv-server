#include <chrono>
#include <cstddef>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#include "buffer.hpp"
#include "resp_parser.hpp"

namespace {

using Clock = std::chrono::steady_clock;

// Exactly 32 bytes: *3\r\n$3\r\nSET\r\n$4\r\nkey1\r\n$4\r\nval1\r\n
constexpr std::string_view kSampleCmd = "*3\r\n$3\r\nSET\r\n$4\r\nkey1\r\n$4\r\nval1\r\n";

std::string make_batch(std::size_t count) {
    std::string batch;
    batch.reserve(count * kSampleCmd.size());
    for (std::size_t i = 0; i < count; ++i) {
        batch.append(kSampleCmd);
    }
    return batch;
}

double bench_string_erase(const std::string& batch, bool with_parser, std::size_t& checksum) {
    std::string str = batch;
    std::vector<std::string_view> args;
    args.reserve(8);

    auto t0 = Clock::now();
    std::size_t acc = 0;
    while (!str.empty()) {
        std::size_t consumed = kSampleCmd.size();
        if (with_parser) {
            auto res = RespParser::parse(str, args);
            if (res.status != ParseStatus::Success) {
                break;
            }
            consumed = res.consumed;
            acc += args.size();
            args.clear();
        } else {
            acc += static_cast<unsigned char>(str[0]);
        }
        str.erase(0, consumed);
    }
    auto t1 = Clock::now();
    checksum += acc;
    return std::chrono::duration<double, std::milli>(t1 - t0).count();
}

double bench_muduo_buffer(const std::string& batch, bool with_parser, std::size_t& checksum) {
    Buffer buf(4096, 2 * 1024 * 1024);
    buf.append(batch);
    std::vector<std::string_view> args;
    args.reserve(8);

    auto t0 = Clock::now();
    std::size_t acc = 0;
    while (buf.readable_bytes() > 0) {
        std::size_t consumed = kSampleCmd.size();
        if (with_parser) {
            auto res = RespParser::parse(buf.readable_view(), args);
            if (res.status != ParseStatus::Success) {
                break;
            }
            consumed = res.consumed;
            acc += args.size();
            args.clear();
        } else {
            acc += static_cast<unsigned char>(buf.readable_view()[0]);
        }
        buf.retrieve(consumed);
    }
    auto t1 = Clock::now();
    checksum += acc;
    return std::chrono::duration<double, std::milli>(t1 - t0).count();
}

void run_streaming_bench(std::size_t rounds, std::size_t& checksum) {
    // Each round appends 8 commands (256B) and consumes 7 commands (224B),
    // leaving a 32B residual tail to trigger frequent erase/compact behavior.
    const std::string chunk = make_batch(8);
    const std::size_t consume_per_round = kSampleCmd.size() * 7;

    // 1. std::string::erase(0, n)
    std::string str;
    str.reserve(4096);
    auto t0 = Clock::now();
    std::size_t acc1 = 0;
    for (std::size_t r = 0; r < rounds; ++r) {
        str.append(chunk);
        for (std::size_t i = 0; i < 7; ++i) {
            acc1 += static_cast<unsigned char>(str[0]);
            str.erase(0, kSampleCmd.size());
        }
        // Keep residual bounded at 1 command (32B) by draining excess when needed
        if (str.size() > kSampleCmd.size() * 16) {
            str.erase(0, str.size() - kSampleCmd.size());
        }
    }
    auto t1 = Clock::now();
    double ms_str = std::chrono::duration<double, std::milli>(t1 - t0).count();

    // 2. Buffer::retrieve(n) + lazy compact
    Buffer buf(4096, 1024 * 1024);
    auto t2 = Clock::now();
    std::size_t acc2 = 0;
    for (std::size_t r = 0; r < rounds; ++r) {
        buf.append(chunk);
        for (std::size_t i = 0; i < 7; ++i) {
            acc2 += static_cast<unsigned char>(buf.readable_view()[0]);
            buf.retrieve(kSampleCmd.size());
        }
        if (buf.readable_bytes() > kSampleCmd.size() * 16) {
            buf.retrieve(buf.readable_bytes() - kSampleCmd.size());
        }
    }
    auto t3 = Clock::now();
    double ms_buf = std::chrono::duration<double, std::milli>(t3 - t2).count();

    (void)consume_per_round;
    checksum += acc1 + acc2;
    std::printf("\n[Exp 1B: Streaming Half-Packet Workload (%zu rounds x 7 cmds = %zu ops)]\n",
                rounds, rounds * 7);
    std::printf("%-34s | %10s | %10s | %8s\n", "Implementation", "Total(ms)", "ns/op", "Speedup");
    std::printf("------------------------------------------------------------------------\n");
    std::printf("%-34s | %10.3f | %10.2f | %7.2fx\n",
                "std::string::erase(0, n)", ms_str, (ms_str * 1e6) / (rounds * 7), 1.0);
    std::printf("%-34s | %10.3f | %10.2f | %7.2fx\n",
                "Buffer::retrieve(n) + Compact", ms_buf, (ms_buf * 1e6) / (rounds * 7),
                ms_str / ms_buf);
}

}  // namespace

int main() {
    std::size_t checksum = 0;

    std::printf("[Exp 1A: Sticky-Packet Batch Drain (32B RESP commands)]\n");
    std::printf("%-30s | %12s | %12s | %9s\n",
                "Batch (Mode)", "erase(ms)", "Buffer(ms)", "Speedup");
    std::printf("------------------------------------------------------------------------\n");

    const std::vector<std::size_t> counts = {1000, 5000, 20000};
    for (bool with_parser : {false, true}) {
        const char* mode = with_parser ? "parse+drain" : "drain-only";
        for (std::size_t n : counts) {
            std::string batch = make_batch(n);
            double ms_erase = bench_string_erase(batch, with_parser, checksum);
            double ms_buf = bench_muduo_buffer(batch, with_parser, checksum);

            char label[64];
            std::snprintf(label, sizeof(label), "%zu cmds (%zuKB, %s)",
                          n, (n * kSampleCmd.size()) / 1024, mode);
            std::printf("%-30s | %12.3f | %12.3f | %8.2fx\n",
                        label, ms_erase, ms_buf, ms_erase / ms_buf);
        }
    }

    run_streaming_bench(200000, checksum);
    std::printf("\n(checksum=%zu)\n", checksum);
    return 0;
}