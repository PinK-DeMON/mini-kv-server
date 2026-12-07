#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <list>
#include <new>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "lru_cache.hpp"

// ========== 1. 全局 operator new 计数（用于实验 1：异构查找堆分配验证） ==========
namespace {

std::atomic<bool> g_track_alloc{false};
std::atomic<std::size_t> g_alloc_count{0};

} // namespace

void* operator new(std::size_t size) {
    if (g_track_alloc.load(std::memory_order_relaxed)) {
        g_alloc_count.fetch_add(1, std::memory_order_relaxed);
    }
    if (size == 0) size = 1;
    if (void* ptr = std::malloc(size)) {
        return ptr;
    }
    throw std::bad_alloc();
}

void operator delete(void* ptr) noexcept {
    std::free(ptr);
}

void operator delete(void* ptr, std::size_t) noexcept {
    std::free(ptr);
}

namespace {

// 读取 Linux /proc/self/status 中的 VmRSS（单位：KB）
std::size_t read_vm_rss_kb() {
    std::ifstream ifs("/proc/self/status");
    std::string line;
    while (std::getline(ifs, line)) {
        if (line.rfind("VmRSS:", 0) == 0) {
            std::istringstream iss(line.substr(6));
            std::size_t kb = 0;
            iss >> kb;
            return kb;
        }
    }
    return 0;
}

// 构造固定长度字符串（如 15B 或 16B）
std::string make_fixed_str(char prefix, std::size_t idx, std::size_t total_len) {
    std::string num = std::to_string(idx);
    if (num.size() + 1 >= total_len) {
        return std::string(1, prefix) + num.substr(0, total_len - 1);
    }
    std::string s(total_len, '0');
    s[0] = prefix;
    std::copy(num.begin(), num.end(), s.end() - static_cast<std::ptrdiff_t>(num.size()));
    return s;
}

// 对照组：与 LRUCache 完全同构，唯一区别是构造时不做 cache_.reserve(capacity)
class NoReserveLRUCache {
public:
    explicit NoReserveLRUCache(std::size_t capacity) : capacity_(capacity) {}

    void set(std::string key, std::string value) {
        if (auto it = cache_.find(key); it != cache_.end()) {
            it->second->value = std::move(value);
            cache_list_.splice(cache_list_.begin(), cache_list_, it->second);
            return;
        }
        if (cache_.size() < capacity_) {
            cache_list_.push_front(Node{std::move(key), std::move(value), std::nullopt});
            auto it = cache_list_.begin();
            cache_.emplace(it->key, it);
        } else {
            auto it = std::prev(cache_list_.end());
            auto node = cache_.extract(it->key);
            it->key = std::move(key);
            it->value = std::move(value);
            node.key() = it->key;
            cache_.insert(std::move(node));
            cache_list_.splice(cache_list_.begin(), cache_list_, it);
        }
    }

private:
    std::size_t capacity_;
    struct Node {
        std::string key;
        std::string value;
        std::optional<std::chrono::steady_clock::time_point> expire_at;
    };
    std::list<Node> cache_list_;
    std::unordered_map<std::string_view, std::list<Node>::iterator> cache_;
};

// 实验 1：异构查找堆分配次数对比
void run_heterogeneous_lookup(std::ofstream& summary) {
    constexpr std::size_t kQueries = 100000;
    const std::string long_key(40, 'k');      // >15B，避开 SSO
    const std::string short_val = "v";        // <=15B，避免返回值拷贝堆分配干扰
    const std::string_view key_sv(long_key);

    // 对照组：传统 C++17 unordered_map<std::string, int>
    std::unordered_map<std::string, int> std_map;
    std_map.emplace(long_key, 1);

    volatile std::size_t sink = 0;
    g_alloc_count.store(0);
    g_track_alloc.store(true);
    for (std::size_t i = 0; i < kQueries; ++i) {
        auto it = std_map.find(std::string(key_sv)); // C++17 无透明哈希，被迫构造临时 std::string
        if (it != std_map.end()) sink += static_cast<std::size_t>(it->second);
    }
    g_track_alloc.store(false);
    const std::size_t alloc_std_map = g_alloc_count.load();

    // 实验组：本项目 LRUCache（unordered_map<std::string_view, ListIter>）
    LRUCache cache(16);
    cache.set(long_key, short_val);

    g_alloc_count.store(0);
    g_track_alloc.store(true);
    for (std::size_t i = 0; i < kQueries; ++i) {
        auto res = cache.get(key_sv);
        if (res.has_value()) sink += res->size();
    }
    g_track_alloc.store(false);
    const std::size_t alloc_lru = g_alloc_count.load();

    std::cout << "[Exp 1: Heterogeneous Lookup (100k x 40B key)]\n"
              << "  unordered_map<std::string> heap allocs : " << alloc_std_map << "\n"
              << "  LRUCache<string_view key>  heap allocs : " << alloc_lru << "\n\n";
    summary << "alloc_std_map_100k," << alloc_std_map << "\n";
    summary << "alloc_lru_sv_100k," << alloc_lru << "\n";
}

// 实验 2：单条目真实内存开销（独立子进程运行，防 glibc 空闲块复用干扰）
void run_memory_exp(std::size_t payload_len, const std::string& tag) {
    constexpr std::size_t kEntries = 1000000;
    const std::size_t rss_before = read_vm_rss_kb();
    {
        LRUCache cache(kEntries);
        for (std::size_t i = 0; i < kEntries; ++i) {
            cache.set(make_fixed_str('k', i, payload_len),
                      make_fixed_str('v', i, payload_len));
        }
        const std::size_t rss_after = read_vm_rss_kb();
        const std::size_t delta_kb = (rss_after > rss_before) ? (rss_after - rss_before) : 0;
        const double bytes_per_entry = static_cast<double>(delta_kb) * 1024.0 / static_cast<double>(kEntries);
        const double payload_bytes = static_cast<double>(payload_len * 2);
        const double amp = bytes_per_entry / payload_bytes;

        std::cout << "[Exp 2: Memory Overhead (" << tag << ", 1M entries)]\n"
                  << "  VmRSS before   : " << rss_before << " KB\n"
                  << "  VmRSS after    : " << rss_after << " KB\n"
                  << "  Delta          : " << std::fixed << std::setprecision(2)
                  << (static_cast<double>(delta_kb) / 1024.0) << " MB\n"
                  << "  Bytes / entry  : " << bytes_per_entry << " B "
                  << "(payload=" << payload_bytes << " B, amplification=" << amp << "x)\n\n";

        std::ofstream ofs("bench/results/summary.csv", std::ios::app);
        ofs << "mem_bytes_per_entry_" << tag << "," << std::fixed << std::setprecision(2)
            << bytes_per_entry << "\n";
        ofs << "mem_delta_mb_" << tag << "," << (static_cast<double>(delta_kb) / 1024.0) << "\n";
    }
}

// 实验 3：100 万次 set 的 rehash 尾延迟对比
void run_rehash_exp() {
    constexpr std::size_t kCount = 1000000;
    constexpr std::size_t kBucketWindow = 1000;

    // 预先生成全部 key/value，避免字符串构造混入 set 计时
    std::vector<std::string> keys_a, vals_a, keys_b, vals_b;
    keys_a.reserve(kCount);
    vals_a.reserve(kCount);
    keys_b.reserve(kCount);
    vals_b.reserve(kCount);
    for (std::size_t i = 0; i < kCount; ++i) {
        std::string k = make_fixed_str('k', i, 16);
        std::string v = make_fixed_str('v', i, 16);
        keys_a.push_back(k);
        vals_a.push_back(v);
        keys_b.push_back(std::move(k));
        vals_b.push_back(std::move(v));
    }

    std::vector<std::int64_t> lat_no_res(kCount);
    std::vector<std::int64_t> lat_with_res(kCount);

    {
        NoReserveLRUCache cache(kCount);
        for (std::size_t i = 0; i < kCount; ++i) {
            auto t0 = std::chrono::steady_clock::now();
            cache.set(std::move(keys_a[i]), std::move(vals_a[i]));
            auto t1 = std::chrono::steady_clock::now();
            lat_no_res[i] = std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count();
        }
    }
    {
        LRUCache cache(kCount);
        for (std::size_t i = 0; i < kCount; ++i) {
            auto t0 = std::chrono::steady_clock::now();
            cache.set(std::move(keys_b[i]), std::move(vals_b[i]));
            auto t1 = std::chrono::steady_clock::now();
            lat_with_res[i] = std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count();
        }
    }

    // 输出按 1000 次分桶的最大延迟尖刺序列（用于画时序尖刺图）
    {
        std::ofstream spikes("bench/results/rehash_spikes.csv");
        spikes << "op_index,no_reserve_max_ns,with_reserve_max_ns\n";
        for (std::size_t base = 0; base < kCount; base += kBucketWindow) {
            std::int64_t max_no = 0;
            std::int64_t max_with = 0;
            for (std::size_t j = base; j < base + kBucketWindow && j < kCount; ++j) {
                if (lat_no_res[j] > max_no) max_no = lat_no_res[j];
                if (lat_with_res[j] > max_with) max_with = lat_with_res[j];
            }
            spikes << (base + kBucketWindow) << "," << max_no << "," << max_with << "\n";
        }
    }

    auto pct = [](std::vector<std::int64_t>& v, double p) -> std::int64_t {
        std::size_t idx = static_cast<std::size_t>(p * static_cast<double>(v.size() - 1));
        return v[idx];
    };
    std::sort(lat_no_res.begin(), lat_no_res.end());
    std::sort(lat_with_res.begin(), lat_with_res.end());

    std::ofstream pf("bench/results/rehash_percentiles.csv");
    pf << "percentile,no_reserve_ns,with_reserve_ns\n";

    struct PctSpec { const char* name; double p; };
    const PctSpec specs[] = {
        {"P50", 0.50}, {"P90", 0.90}, {"P99", 0.99},
        {"P99.9", 0.999}, {"P99.99", 0.9999}, {"Max", 1.0}
    };

    std::cout << "[Exp 3: 1M set() Tail Latency (No Reserve vs With Reserve)]\n";
    for (const auto& s : specs) {
        auto a = pct(lat_no_res, s.p);
        auto b = pct(lat_with_res, s.p);
        std::cout << "  " << std::setw(6) << s.name
                  << " | no_reserve: " << std::setw(10) << a << " ns"
                  << " | with_reserve: " << std::setw(10) << b << " ns\n";
        pf << s.name << "," << a << "," << b << "\n";
    }
    std::cout << "\n";
}

// 实验 4：steady_clock::now() vDSO 开销 vs LRUCache::get() 平均耗时
void run_clock_exp(std::ofstream& summary) {
    constexpr std::size_t kClockIters = 10000000;
    volatile std::int64_t sink = 0;

    auto t0 = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < kClockIters; ++i) {
        sink += std::chrono::steady_clock::now().time_since_epoch().count();
    }
    auto t1 = std::chrono::steady_clock::now();
    const double clock_ns =
        static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count()) /
        static_cast<double>(kClockIters);

    constexpr std::size_t kCacheSize = 100000;
    constexpr std::size_t kGetIters = 1000000;
    LRUCache cache(kCacheSize);
    std::vector<std::string> keys;
    keys.reserve(kCacheSize);
    for (std::size_t i = 0; i < kCacheSize; ++i) {
        std::string k = make_fixed_str('k', i, 16);
        cache.set(k, make_fixed_str('v', i, 16), LRUCache::now_unix_ms() + 600000);
        keys.push_back(std::move(k));
    }

    // 预热
    for (std::size_t i = 0; i < 10000; ++i) {
        auto r = cache.get(keys[i]);
        if (r.has_value()) sink += static_cast<std::int64_t>(r->size());
    }

    auto g0 = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < kGetIters; ++i) {
        auto r = cache.get(keys[(i * 2654435761ULL) % kCacheSize]);
        if (r.has_value()) sink += static_cast<std::int64_t>(r->size());
    }
    auto g1 = std::chrono::steady_clock::now();
    const double get_ns =
        static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(g1 - g0).count()) /
        static_cast<double>(kGetIters);

    const double ratio = (clock_ns / get_ns) * 100.0;
    std::cout << "[Exp 4: Clock Cost (vDSO) vs LRUCache::get()]\n"
              << "  steady_clock::now() avg : " << std::fixed << std::setprecision(2) << clock_ns << " ns\n"
              << "  LRUCache::get()     avg : " << get_ns << " ns\n"
              << "  Clock share of get()    : " << ratio << " %\n\n";

    summary << "clock_now_ns," << std::fixed << std::setprecision(2) << clock_ns << "\n";
    summary << "lru_get_ns," << get_ns << "\n";
    summary << "clock_ratio_pct," << ratio << "\n";
}

} // namespace

int main(int argc, char* argv[]) {
    std::filesystem::create_directories("bench/results");
    std::string mode = (argc >= 2) ? argv[1] : "all";

    if (mode == "mem15") {
        run_memory_exp(15, "15B_SSO");
        return 0;
    }
    if (mode == "mem16") {
        run_memory_exp(16, "16B_Heap");
        return 0;
    }
    if (mode == "rehash") {
        run_rehash_exp();
        return 0;
    }
    if (mode == "core") {
        std::ofstream summary("bench/results/summary.csv");
        summary << "metric,value\n";
        run_heterogeneous_lookup(summary);
        run_clock_exp(summary);
        return 0;
    }

    std::cerr << "Usage: lru_deep_dive_bench <core|mem15|mem16|rehash>\n";
    return 1;
}