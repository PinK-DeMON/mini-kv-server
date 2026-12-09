#include <gtest/gtest.h>

#include <string>
#include <string_view>
#include <vector>

#include "resp_parser.hpp"

TEST(RespParserTest, SingleCommandsAndEmptyBulk) {
    std::vector<std::string_view> args;

    // 1. PING
    std::string ping = "*1\r\n$4\r\nPING\r\n";
    auto res = RespParser::parse(ping, args);
    ASSERT_EQ(res.status, ParseStatus::Success);
    EXPECT_EQ(res.consumed, ping.size());
    ASSERT_EQ(args.size(), 1u);
    EXPECT_EQ(args[0], "PING");

    // 2. SET k v EX 10
    std::string set_cmd = "*5\r\n$3\r\nSET\r\n$1\r\nk\r\n$1\r\nv\r\n$2\r\nEX\r\n$2\r\n10\r\n";
    res = RespParser::parse(set_cmd, args);
    ASSERT_EQ(res.status, ParseStatus::Success);
    EXPECT_EQ(res.consumed, set_cmd.size());
    ASSERT_EQ(args.size(), 5u);
    EXPECT_EQ(args[0], "SET");
    EXPECT_EQ(args[1], "k");
    EXPECT_EQ(args[2], "v");
    EXPECT_EQ(args[3], "EX");
    EXPECT_EQ(args[4], "10");

    // 3. Empty bulk string ($0\r\n\r\n) and 2KB value (> kMaxArgs)
    std::string large_val(2048, 'x');
    std::string edge_cmd =
        "*3\r\n$3\r\nSET\r\n$0\r\n\r\n$2048\r\n" + large_val + "\r\n";
    res = RespParser::parse(edge_cmd, args);
    ASSERT_EQ(res.status, ParseStatus::Success);
    EXPECT_EQ(res.consumed, edge_cmd.size());
    ASSERT_EQ(args.size(), 3u);
    EXPECT_EQ(args[1], "");
    EXPECT_EQ(args[2], large_val);
}

TEST(RespParserTest, PartialPacketEveryPrefix) {
    std::string full = "*3\r\n$3\r\nSET\r\n$3\r\nkey\r\n$6\r\nab\r\ncd\r\n";
    std::vector<std::string_view> args;

    // Every prefix from 0 to full.size() - 1 must return NeedMore and leave args empty
    for (std::size_t len = 0; len < full.size(); ++len) {
        auto res = RespParser::parse(std::string_view(full.data(), len), args);
        EXPECT_EQ(res.status, ParseStatus::NeedMore) << "Failed at prefix len=" << len;
        EXPECT_EQ(res.consumed, 0u);
        EXPECT_TRUE(args.empty());
    }

    // Complete packet succeeds
    auto res = RespParser::parse(full, args);
    ASSERT_EQ(res.status, ParseStatus::Success);
    EXPECT_EQ(res.consumed, full.size());
    ASSERT_EQ(args.size(), 3u);
    EXPECT_EQ(args[0], "SET");
    EXPECT_EQ(args[1], "key");
    EXPECT_EQ(args[2], "ab\r\ncd");
}

TEST(RespParserTest, StickyPacketsAndTrailingPartial) {
    std::string cmd1 = "*1\r\n$4\r\nPING\r\n";
    std::string cmd2 = "*2\r\n$3\r\nGET\r\n$3\r\nfoo\r\n";
    std::string cmd3 = "*3\r\n$3\r\nSET\r\n$1\r\na\r\n$1\r\nb\r\n";
    std::string partial = "*2\r\n$3\r\nDEL\r\n$2\r\nk";
    std::string stream = cmd1 + cmd2 + cmd3 + partial;

    std::string_view view(stream);
    std::vector<std::string_view> args;

    // Command 1
    auto res = RespParser::parse(view, args);
    ASSERT_EQ(res.status, ParseStatus::Success);
    EXPECT_EQ(res.consumed, cmd1.size());
    ASSERT_EQ(args.size(), 1u);
    EXPECT_EQ(args[0], "PING");
    view.remove_prefix(res.consumed);

    // Command 2
    res = RespParser::parse(view, args);
    ASSERT_EQ(res.status, ParseStatus::Success);
    EXPECT_EQ(res.consumed, cmd2.size());
    ASSERT_EQ(args.size(), 2u);
    EXPECT_EQ(args[0], "GET");
    EXPECT_EQ(args[1], "foo");
    view.remove_prefix(res.consumed);

    // Command 3
    res = RespParser::parse(view, args);
    ASSERT_EQ(res.status, ParseStatus::Success);
    EXPECT_EQ(res.consumed, cmd3.size());
    ASSERT_EQ(args.size(), 3u);
    EXPECT_EQ(args[0], "SET");
    EXPECT_EQ(args[1], "a");
    EXPECT_EQ(args[2], "b");
    view.remove_prefix(res.consumed);

    // Trailing partial command 4
    res = RespParser::parse(view, args);
    EXPECT_EQ(res.status, ParseStatus::NeedMore);
    EXPECT_EQ(res.consumed, 0u);
    EXPECT_TRUE(args.empty());
    EXPECT_EQ(view, partial);
}

TEST(RespParserTest, BinarySafeEmbeddedCrlfAndNull) {
    std::string binary_val("a\r\nb\0c\r\n", 8);
    std::string req = "*3\r\n$3\r\nSET\r\n$3\r\nbin\r\n$8\r\n" + binary_val + "\r\n";

    std::vector<std::string_view> args;
    auto res = RespParser::parse(req, args);
    ASSERT_EQ(res.status, ParseStatus::Success);
    EXPECT_EQ(res.consumed, req.size());
    ASSERT_EQ(args.size(), 3u);
    EXPECT_EQ(args[2].size(), 8u);
    EXPECT_EQ(args[2], binary_val);

    // Verify zero-copy: string_view points directly inside req's buffer
    const char* begin = req.data();
    const char* end = req.data() + req.size();
    for (const auto& arg : args) {
        EXPECT_GE(arg.data(), begin);
        EXPECT_LE(arg.data() + arg.size(), end);
    }
}

TEST(RespParserTest, MalformedPacketsReturnFailureAndClearArgs) {
    std::vector<std::string> bad_inputs = {
        "PING\r\n",                              // missing '*'
        "*\r\n",                                 // empty count
        "*0\r\n",                                // zero args
        "*-1\r\n",                               // negative args
        "*abc\r\n",                              // non-numeric args
        "*3x\r\n",                               // trailing junk in count
        "*999999999\r\n",                        // exceeds kMaxArgs
        "*" + std::string(100, '1'),             // oversized header without CRLF
        "*1\r\n#4\r\nPING\r\n",                  // missing '$'
        "*1\r\n$-1\r\n",                         // negative bulk length
        "*1\r\n$999999999\r\n",                  // exceeds kMaxBulkSize
        "*1\r\n$4\r\nPINGXX",                    // bad trailing delimiter
        "*2\r\n$3\r\nGET\r\n$3\r\nfooXX",        // failure on 2nd arg (tests clear)
    };

    std::vector<std::string_view> args;
    for (const auto& bad : bad_inputs) {
        auto res = RespParser::parse(bad, args);
        EXPECT_EQ(res.status, ParseStatus::Failure) << "Expected Failure for: " << bad;
        EXPECT_EQ(res.consumed, 0u);
        EXPECT_TRUE(args.empty());
    }
}