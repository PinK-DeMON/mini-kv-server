#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <unistd.h>
#include <vector>

#include "async_aof_logger.hpp"
#include "fd_guard.hpp"

namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

const fs::path kResultDir = "bench/results/async_aof_logger_bench";

struct LatencyStats {
    double qps = 0.0;
    double mb_per_sec = 0.0;
    double avg_us = 0.0;
    double p50_us = 0.0;
    double p99_us = 0.0;
    double p999_us = 0.0;
    double max_us = 0.0;
    double elapsed_sec = 0.0;
};

double percentile(const std::vector<double>& sorted, double p) {
    if (sorted.empty()) return 0.0;
    const std::size_t idx = std::min(
        sorted.size() - 1,
        static_cast<std::size_t>(static_cast<double>(sorted.size() - 1) * p));
    return sorted[idx];
}

LatencyStats summarize(std::vector<double>& lat_us, double elapsed_sec, std::size_t bytes_per_op) {
    std::sort(lat_us.begin(), lat_us.end());
    double sum = 0.0;
    for (double v : lat_us) sum += v;

    LatencyStats st;
    st.elapsed_sec = elapsed_sec;
    st.qps = static_cast<double>(lat_us.size()) / elapsed_sec;
    st.mb_per_sec = (static_cast<double>(lat_us.size() * bytes_per_op) / (1024.0 * 1024.0)) / elapsed_sec;
    st.avg_us = sum / static_cast<double>(lat_us.size());
    st.p50_us = percentile(lat_us, 0.50);
    st.p99_us = percentile(lat_us, 0.99);
    st.p999_us = percentile(lat_us, 0.999);
    st.max_us = lat_us.back();
    return st;
}

std::string make_temp_aof_path(const std::string& tag) {
    return (fs::current_path() / "build" / ("mini_kv_bench_" + tag + ".aof")).string();
}

// 64B 模拟 RESP 写命令载荷
std::string make_record_64b() {
    std::string s = "*3\r\n$3\r\nSET\r\n$10\r\nkey_000001\r\n$20\r\nval_0123456789abcdef\r\n";
    s.resize(64, 'A');
    return s;
}

LatencyStats run_aof_policy_bench(const std::string& tag,
                                  FsyncPolicy policy,
                                  std::size_t threshold,
                                  std::size_t ops) {
    const std::string path = make_temp_aof_path(tag);
    fs::remove(path);

    const std::string record = make_record_64b();
    std::vector<double> lat_us;
    lat_us.reserve(ops);

    double elapsed_sec = 0.0;
    {
        AsyncAofLogger logger(path, policy, threshold, std::chrono::milliseconds(1000));
        const auto t_start = Clock::now();
        for (std::size_t i = 0; i < ops; ++i) {
            const auto t0 = Clock::now();
            logger.append(record);
            const auto t1 = Clock::now();
            lat_us.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
        }
        const auto t_end = Clock::now();
        elapsed_sec = std::chrono::duration<double>(t_end - t_start).count();
        logger.stop();
    }

    fs::remove(path);
    return summarize(lat_us, elapsed_sec, record.size() + 4);
}

// Exp 2: 单独测量 4KB write() 与 fsync() 的原生系统调用耗时
std::pair<LatencyStats, LatencyStats> run_write_vs_fsync(std::size_t write_iters,
                                                         std::size_t fsync_iters) {
    const std::string path = make_temp_aof_path("write_vs_fsync");
    fs::remove(path);

    int raw_fd = ::open(path.c_str(), O_CREAT | O_RDWR | O_TRUNC | O_CLOEXEC, 0644);
    if (raw_fd < 0) {
        throw std::system_error(errno, std::generic_category(), "open failed");
    }
    FdGuard fd(raw_fd);
    std::vector<char> page(4096, 'Z');

    // (1) 纯 4KB write()
    std::vector<double> write_lat;
    write_lat.reserve(write_iters);
    const auto wt0 = Clock::now();
    for (std::size_t i = 0; i < write_iters; ++i) {
        const auto t0 = Clock::now();
        ssize_t n = ::write(fd.get(), page.data(), page.size());
        const auto t1 = Clock::now();
        if (n != static_cast<ssize_t>(page.size())) {
            throw std::runtime_error("short/failed write in bench");
        }
        write_lat.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
    }
    const double w_sec = std::chrono::duration<double>(Clock::now() - wt0).count();

    // (2) 每次 4KB write() 制造脏页后单独计量 fsync()
    std::vector<double> fsync_lat;
    fsync_lat.reserve(fsync_iters);
    const auto ft0 = Clock::now();
    for (std::size_t i = 0; i < fsync_iters; ++i) {
        if (::write(fd.get(), page.data(), page.size()) != static_cast<ssize_t>(page.size())) {
            throw std::runtime_error("write before fsync failed");
        }
        const auto t0 = Clock::now();
        int rc = ::fsync(fd.get());
        const auto t1 = Clock::now();
        if (rc < 0) {
            throw std::system_error(errno, std::generic_category(), "fsync failed");
        }
        fsync_lat.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
    }
    const double f_sec = std::chrono::duration<double>(Clock::now() - ft0).count();

    fd = FdGuard();
    fs::remove(path);

    return {summarize(write_lat, w_sec, 4096), summarize(fsync_lat, f_sec, 4096)};
}

void print_row(const std::string& label, const LatencyStats& s) {
    std::cout << std::left << std::setw(22) << label
              << std::right << std::fixed
              << std::setw(12) << std::setprecision(0) << s.qps
              << std::setw(10) << std::setprecision(2) << s.mb_per_sec
              << std::setw(11) << std::setprecision(2) << s.avg_us
              << std::setw(11) << std::setprecision(2) << s.p50_us
              << std::setw(11) << std::setprecision(2) << s.p99_us
              << std::setw(11) << std::setprecision(2) << s.p999_us
              << std::setw(11) << std::setprecision(2) << s.max_us << "\n";
}

void print_header() {
    std::cout << std::left << std::setw(22) << "Case"
              << std::right << std::setw(12) << "QPS(ops/s)"
              << std::setw(10) << "MB/s"
              << std::setw(11) << "Avg(us)"
              << std::setw(11) << "P50(us)"
              << std::setw(11) << "P99(us)"
              << std::setw(11) << "P99.9(us)"
              << std::setw(11) << "Max(us)" << "\n"
              << std::string(99, '-') << "\n";
}

void write_csv_row(std::ofstream& ofs, const std::string& exp, const std::string& name, const LatencyStats& s) {
    ofs << exp << "," << name << "," << std::fixed << std::setprecision(2)
        << s.qps << "," << s.mb_per_sec << "," << s.avg_us << ","
        << s.p50_us << "," << s.p99_us << "," << s.p999_us << "," << s.max_us << "\n";
}

}  // namespace

int main(int argc, char** argv) {
    std::string mode = "all";
    if (argc >= 3 && std::strcmp(argv[1], "--mode") == 0) {
        mode = argv[2];
    }

    if (mode == "all") {
        fs::create_directories(kResultDir);
        std::ofstream csv(kResultDir / "summary.csv");
        csv << "exp,name,qps,mb_per_sec,avg_us,p50_us,p99_us,p999_us,max_us\n";

        std::cout << "\n[Exp 1: FsyncPolicy Comparison (64B record, threshold=64KB)]\n";
        print_header();
        const auto s_always = run_aof_policy_bench("always", FsyncPolicy::kAlways, 64 * 1024, 300);
        const auto s_everysec = run_aof_policy_bench("everysec", FsyncPolicy::kEverySec, 64 * 1024, 200000);
        const auto s_no = run_aof_policy_bench("no", FsyncPolicy::kNo, 64 * 1024, 200000);
        print_row("kAlways (2k ops)", s_always);
        print_row("kEverySec (200k ops)", s_everysec);
        print_row("kNo (200k ops)", s_no);
        write_csv_row(csv, "exp1", "kAlways", s_always);
        write_csv_row(csv, "exp1", "kEverySec", s_everysec);
        write_csv_row(csv, "exp1", "kNo", s_no);

        std::cout << "\n[Exp 2: Raw 4KB write() vs fsync() Syscall Latency]\n";
        print_header();
        const auto [s_write, s_fsync] = run_write_vs_fsync(2000, 200);
        print_row("write(4KB) x2000", s_write);
        print_row("fsync() x200", s_fsync);
        write_csv_row(csv, "exp2", "write_4KB", s_write);
        write_csv_row(csv, "exp2", "fsync", s_fsync);

        std::cout << "\n[Exp 3: Batch Threshold Curve (kEverySec, 200k x 64B records)]\n";
        print_header();
        const auto b_4k = run_aof_policy_bench("b4k", FsyncPolicy::kEverySec, 4 * 1024, 200000);
        const auto b_64k = run_aof_policy_bench("b64k", FsyncPolicy::kEverySec, 64 * 1024, 200000);
        const auto b_1m = run_aof_policy_bench("b1m", FsyncPolicy::kEverySec, 1024 * 1024, 200000);
        print_row("threshold=4KB", b_4k);
        print_row("threshold=64KB", b_64k);
        print_row("threshold=1MB", b_1m);
        write_csv_row(csv, "exp3", "4KB", b_4k);
        write_csv_row(csv, "exp3", "64KB", b_64k);
        write_csv_row(csv, "exp3", "1MB", b_1m);

        std::cout << "\nSaved CSV to " << (kResultDir / "summary.csv") << "\n";
        return 0;
    }

    // 单模式入口（供 strace -c -f 单独统计 write / fsync 系统调用次数）
    print_header();
    if (mode == "batch_4k") {
        print_row("threshold=4KB", run_aof_policy_bench("b4k", FsyncPolicy::kEverySec, 4 * 1024, 200000));
    } else if (mode == "batch_64k") {
        print_row("threshold=64KB", run_aof_policy_bench("b64k", FsyncPolicy::kEverySec, 64 * 1024, 200000));
    } else if (mode == "batch_1m") {
        print_row("threshold=1MB", run_aof_policy_bench("b1m", FsyncPolicy::kEverySec, 1024 * 1024, 200000));
    } else {
        std::cerr << "Unknown mode: " << mode << " (valid: all, batch_4k, batch_64k, batch_1m)\n";
        return 1;
    }
    return 0;
}