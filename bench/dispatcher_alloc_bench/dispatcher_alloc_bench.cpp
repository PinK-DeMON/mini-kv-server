#include <cstdio>
#include <cstdlib>
#include <new>
#include <string>
#include <string_view>
#include <vector>

#include "command_dispatcher.hpp"
#include "resp_parser.hpp"
#include "sharded_lru_cache.hpp"

namespace {

thread_local bool g_counting = false;
thread_local std::size_t g_alloc_count = 0;
thread_local std::size_t g_alloc_bytes = 0;

struct AllocCounterScope {
    AllocCounterScope() {
        g_alloc_count = 0;
        g_alloc_bytes = 0;
        g_counting = true;
    }
    ~AllocCounterScope() { g_counting = false; }
};

}  // namespace

__attribute__((noinline))
void* operator new(std::size_t size) {
    if (g_counting) {
        ++g_alloc_count;
        g_alloc_bytes += size;
    }
    if (size == 0) {
        size = 1;
    }
    void* ptr = std::malloc(size);
    if (!ptr) {
        throw std::bad_alloc();
    }
    return ptr;
}

__attribute__((noinline))
void operator delete(void* ptr) noexcept {
    std::free(ptr);
}

__attribute__((noinline))
void operator delete(void* ptr, std::size_t) noexcept {
    ::operator delete(ptr);
}

namespace {

std::string encode_resp(const std::vector<std::string>& parts) {
    std::string out = "*" + std::to_string(parts.size()) + "\r\n";
    for (const auto& p : parts) {
        out += "$" + std::to_string(p.size()) + "\r\n";
        out += p;
        out += "\r\n";
    }
    return out;
}

void measure_case(const char* label,
                  CommandDispatcher& dispatcher,
                  const std::string& raw_req,
                  std::vector<std::string_view>& args,
                  std::string& out_buf) {
    out_buf.clear();
    ParseResult res{};
    std::size_t count = 0;
    std::size_t bytes = 0;
    {
        AllocCounterScope scope;
        res = RespParser::parse(raw_req, args);
        if (res.status == ParseStatus::Success) {
            dispatcher.dispatch(args, out_buf);
        }
        args.clear();
        count = g_alloc_count;
        bytes = g_alloc_bytes;
    }
    std::printf("%-38s | status=%d | allocs=%2zu | bytes=%4zu | reply_len=%zu\n",
                label, static_cast<int>(res.status), count, bytes, out_buf.size());
}

}  // namespace

int main() {
#if defined(__SANITIZE_ADDRESS__)
    std::printf("WARNING: Built with ASan; run with --preset release for exact counts!\n");
#endif

    // Reserve generous capacity so unordered_map never rehashes during measurement
    ShardedLRUCache cache(4096, 32);
    CommandDispatcher dispatcher(cache);

    // Pre-warm reusable per-connection parser & output buffers (steady state)
    std::vector<std::string_view> args;
    args.reserve(8);
    std::string out_buf;
    out_buf.reserve(256);

    const std::string short_key = "key_sso_1234";                      // 12 B (<= 15B SSO)
    const std::string short_val = "val_sso_1234";                      // 12 B (<= 15B SSO)
    const std::string long_key  = "key_heap_0123456789abcdef0123456";  // 32 B (> 15B Heap)
    const std::string long_val  = "val_heap_0123456789abcdef0123456";  // 32 B (> 15B Heap)
    const std::string miss_key  = "miss_key_0123456789abcdef012345";   // 31 B (> 15B Heap)

    const std::string req_ping         = encode_resp({"PING"});
    const std::string req_unknown      = encode_resp({"COMMAND", "DOCS"});
    const std::string req_set_sso      = encode_resp({"SET", short_key, short_val});
    const std::string req_get_sso      = encode_resp({"GET", short_key});
    const std::string req_set_heap     = encode_resp({"SET", long_key, long_val});
    const std::string req_set_heap_upd = encode_resp({"SET", long_key, "val_heap_updated_0123456789abcde"});
    const std::string req_get_heap     = encode_resp({"GET", long_key});
    const std::string req_get_miss     = encode_resp({"GET", miss_key});

    // Warmup one unrelated key so allocator & shard tables are initialized
    {
        std::string warm = encode_resp({"SET", "w", "1"});
        RespParser::parse(warm, args);
        dispatcher.dispatch(args, out_buf);
        args.clear();
        out_buf.clear();
    }

    std::printf("Per-Request Heap Allocations (RespParser::parse + CommandDispatcher::dispatch)\n");
    std::printf("Steady state: pre-reserved args(8) & out_buf(256), no map rehash\n");
    std::printf("--------------------------------------------------------------------------------\n");
    measure_case("1. PING",                             dispatcher, req_ping,         args, out_buf);
    measure_case("2. UNKNOWN (COMMAND DOCS)",           dispatcher, req_unknown,      args, out_buf);
    measure_case("3. SET new  (12B+12B, SSO)",          dispatcher, req_set_sso,      args, out_buf);
    measure_case("4. SET upd  (12B+12B, SSO)",          dispatcher, req_set_sso,      args, out_buf);
    measure_case("5. GET hit  (12B+12B, SSO)",          dispatcher, req_get_sso,      args, out_buf);
    measure_case("6. SET new  (32B+32B, Heap)",         dispatcher, req_set_heap,     args, out_buf);
    measure_case("7. SET upd  (32B+32B, Heap)",         dispatcher, req_set_heap_upd, args, out_buf);
    measure_case("8. GET hit  (32B+32B, Heap)",         dispatcher, req_get_heap,     args, out_buf);
    measure_case("9. GET miss (31B key, Heap)",         dispatcher, req_get_miss,     args, out_buf);
    return 0;
}