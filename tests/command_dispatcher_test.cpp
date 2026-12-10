#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "command_dispatcher.hpp"
#include "resp_parser.hpp"
#include "sharded_lru_cache.hpp"

namespace {

constexpr std::size_t kMaxReadBufferSize = 1024 * 1024;  // 1 MB

std::string run_cmd(CommandDispatcher& dispatcher,
                    const std::vector<std::string_view>& args) {
    std::string out;
    dispatcher.dispatch(args, out);
    return out;
}

std::int64_t now_unix_ms() {
    auto dur = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(dur).count();
}

// Simulate Day 15 Connection buffer guard + incremental parse + dispatch loop.
// Returns false if the connection must be closed (oversized buffer or protocol error).
bool feed_connection(CommandDispatcher& dispatcher,
                     std::string& read_buf,
                     std::string_view incoming,
                     std::string& write_buf) {
    if (read_buf.size() + incoming.size() > kMaxReadBufferSize) {
        return false;
    }
    read_buf.append(incoming);

    std::vector<std::string_view> args;
    while (!read_buf.empty()) {
        auto res = RespParser::parse(read_buf, args);
        if (res.status == ParseStatus::NeedMore) {
            break;
        }
        if (res.status == ParseStatus::Failure) {
            return false;
        }
        dispatcher.dispatch(args, write_buf);
        args.clear();
        read_buf.erase(0, res.consumed);
    }
    return true;
}

}  // namespace

TEST(CommandDispatcherTest, BasicCrudAndCaseInsensitive) {
    ShardedLRUCache cache(1024, 32);
    CommandDispatcher dispatcher(cache);

    EXPECT_EQ(run_cmd(dispatcher, {"PING"}), "+PONG\r\n");
    EXPECT_EQ(run_cmd(dispatcher, {"pInG", "hello"}), "$5\r\nhello\r\n");

    EXPECT_EQ(run_cmd(dispatcher, {"GET", "missing"}), "$-1\r\n");
    EXPECT_EQ(run_cmd(dispatcher, {"sEt", "k1", "v1"}), "+OK\r\n");
    EXPECT_EQ(run_cmd(dispatcher, {"gEt", "k1"}), "$2\r\nv1\r\n");

    // Binary value containing \r\n and \0
    std::string bin_val("a\r\nb\0c", 6);
    EXPECT_EQ(run_cmd(dispatcher, {"SET", "bin", bin_val}), "+OK\r\n");
    EXPECT_EQ(run_cmd(dispatcher, {"GET", "bin"}),
              std::string("$6\r\n", 4) + bin_val + "\r\n");

    // Multi-key DEL
    EXPECT_EQ(run_cmd(dispatcher, {"SET", "k2", "v2"}), "+OK\r\n");
    EXPECT_EQ(run_cmd(dispatcher, {"dEl", "k1", "k2", "no_such_key"}), ":2\r\n");
    EXPECT_EQ(run_cmd(dispatcher, {"GET", "k1"}), "$-1\r\n");
    EXPECT_EQ(run_cmd(dispatcher, {"GET", "k2"}), "$-1\r\n");
}

TEST(CommandDispatcherTest, TtlExPxPxatAndExpireSemantics) {
    ShardedLRUCache cache(1024, 32);
    CommandDispatcher dispatcher(cache);

    // SET EX
    EXPECT_EQ(run_cmd(dispatcher, {"SET", "k_ex", "v1", "eX", "3"}), "+OK\r\n");
    std::string ttl_ex = run_cmd(dispatcher, {"TTL", "k_ex"});
    EXPECT_TRUE(ttl_ex == ":2\r\n" || ttl_ex == ":3\r\n") << "Got: " << ttl_ex;

    // SET PX real expiration
    EXPECT_EQ(run_cmd(dispatcher, {"SET", "k_px", "v2", "PX", "120"}), "+OK\r\n");
    EXPECT_EQ(run_cmd(dispatcher, {"GET", "k_px"}), "$2\r\nv2\r\n");
    std::this_thread::sleep_for(std::chrono::milliseconds(180));
    EXPECT_EQ(run_cmd(dispatcher, {"GET", "k_px"}), "$-1\r\n");
    EXPECT_EQ(run_cmd(dispatcher, {"TTL", "k_px"}), ":-2\r\n");

    // Persistent key TTL == -1, then EXPIRE
    EXPECT_EQ(run_cmd(dispatcher, {"SET", "k_exp", "v3"}), "+OK\r\n");
    EXPECT_EQ(run_cmd(dispatcher, {"TTL", "k_exp"}), ":-1\r\n");
    EXPECT_EQ(run_cmd(dispatcher, {"EXPIRE", "k_exp", "3"}), ":1\r\n");
    std::string ttl_exp = run_cmd(dispatcher, {"TTL", "k_exp"});
    EXPECT_TRUE(ttl_exp == ":2\r\n" || ttl_exp == ":3\r\n") << "Got: " << ttl_exp;

    // EXPIRE non-existent key -> :0
    EXPECT_EQ(run_cmd(dispatcher, {"EXPIRE", "no_key", "10"}), ":0\r\n");

    // EXPIRE <= 0 (incl. extreme negative for UBSan check) expires/deletes key
    EXPECT_EQ(run_cmd(dispatcher, {"EXPIRE", "k_exp", "-10000000000000000"}), ":1\r\n");
    EXPECT_EQ(run_cmd(dispatcher, {"GET", "k_exp"}), "$-1\r\n");

    // SET PXAT past timestamp
    EXPECT_EQ(run_cmd(dispatcher, {"SET", "k_past", "v4", "PXAT", "1"}), "+OK\r\n");
    EXPECT_EQ(run_cmd(dispatcher, {"GET", "k_past"}), "$-1\r\n");

    // PEXPIREAT future timestamp
    EXPECT_EQ(run_cmd(dispatcher, {"SET", "k_pexp", "v5"}), "+OK\r\n");
    std::string future_ts = std::to_string(now_unix_ms() + 5000);
    EXPECT_EQ(run_cmd(dispatcher, {"PEXPIREAT", "k_pexp", future_ts}), ":1\r\n");
    EXPECT_EQ(run_cmd(dispatcher, {"GET", "k_pexp"}), "$2\r\nv5\r\n");
}

TEST(CommandDispatcherTest, ErrorHandlingAndUnknownCommandCompatibility) {
    ShardedLRUCache cache(1024, 32);
    CommandDispatcher dispatcher(cache);

    // Wrong number of arguments
    EXPECT_EQ(run_cmd(dispatcher, {"GET"}), "-ERR wrong number of arguments\r\n");
    EXPECT_EQ(run_cmd(dispatcher, {"SET", "only_key"}), "-ERR wrong number of arguments\r\n");
    EXPECT_EQ(run_cmd(dispatcher, {"PING", "a", "b"}), "-ERR wrong number of arguments\r\n");
    EXPECT_EQ(run_cmd(dispatcher, {"DEL"}), "-ERR wrong number of arguments\r\n");
    EXPECT_EQ(run_cmd(dispatcher, {"EXPIRE", "k"}), "-ERR wrong number of arguments\r\n");
    EXPECT_EQ(run_cmd(dispatcher, {"TTL"}), "-ERR wrong number of arguments\r\n");

    // Syntax errors
    EXPECT_EQ(run_cmd(dispatcher, {"SET", "k", "v", "EX"}), "-ERR syntax error\r\n");
    EXPECT_EQ(run_cmd(dispatcher, {"SET", "k", "v", "FOO", "10"}), "-ERR syntax error\r\n");
    EXPECT_EQ(run_cmd(dispatcher, {"SET", "k", "v", "EX", "10", "EXTRA"}), "-ERR syntax error\r\n");

    // Non-integer / trailing garbage / non-positive / overflow (UBSan guard)
    EXPECT_EQ(run_cmd(dispatcher, {"SET", "k", "v", "EX", "abc"}),
              "-ERR value is not an integer or out of range\r\n");
    EXPECT_EQ(run_cmd(dispatcher, {"SET", "k", "v", "EX", "10abc"}),
              "-ERR value is not an integer or out of range\r\n");
    EXPECT_EQ(run_cmd(dispatcher, {"SET", "k", "v", "EX", "0"}),
              "-ERR invalid expire time\r\n");
    EXPECT_EQ(run_cmd(dispatcher, {"SET", "k", "v", "EX", "-5"}),
              "-ERR invalid expire time\r\n");
    EXPECT_EQ(run_cmd(dispatcher, {"SET", "k", "v", "EX", "10000000000000000"}),
              "-ERR invalid expire time\r\n");

    // Unknown commands (incl. redis-cli / redis-benchmark probes and 3-char FOO)
    EXPECT_EQ(run_cmd(dispatcher, {"COMMAND", "DOCS"}), "-ERR unknown command\r\n");
    EXPECT_EQ(run_cmd(dispatcher, {"CONFIG", "GET", "save"}), "-ERR unknown command\r\n");
    EXPECT_EQ(run_cmd(dispatcher, {"FOO", "bar", "baz"}), "-ERR unknown command\r\n");
}

TEST(CommandDispatcherTest, PipelineAndReadBufferDefense) {
    ShardedLRUCache cache(1024, 32);
    CommandDispatcher dispatcher(cache);

    std::string read_buf;
    std::string write_buf;

    // 1. Unknown command + pipelined valid commands keep connection alive
    std::string pipeline =
        "*2\r\n$7\r\nCOMMAND\r\n$4\r\nDOCS\r\n"
        "*1\r\n$4\r\nPING\r\n"
        "*3\r\n$3\r\nSET\r\n$1\r\np\r\n$1\r\n1\r\n"
        "*2\r\n$3\r\nGET\r\n$1\r\np\r\n";
    ASSERT_TRUE(feed_connection(dispatcher, read_buf, pipeline, write_buf));
    EXPECT_TRUE(read_buf.empty());
    EXPECT_EQ(write_buf,
              "-ERR unknown command\r\n+PONG\r\n+OK\r\n$1\r\n1\r\n");

    // 2. Malformed RESP triggers disconnect (returns false)
    std::string bad_read_buf;
    std::string bad_write_buf;
    EXPECT_FALSE(feed_connection(dispatcher, bad_read_buf, "NOT_RESP\r\n", bad_write_buf));

    // 3. Oversized slow/malicious packet exceeding kMaxReadBufferSize triggers disconnect
    std::string huge_read_buf;
    std::string huge_write_buf;
    std::string huge_payload(kMaxReadBufferSize + 64, 'A');
    EXPECT_FALSE(feed_connection(dispatcher, huge_read_buf, huge_payload, huge_write_buf));
}