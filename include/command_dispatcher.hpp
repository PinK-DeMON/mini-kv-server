#pragma once

#include <string_view>
#include <vector>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <string>
#include <chrono>
#include <optional>

#include "sharded_lru_cache.hpp"

class CommandDispatcher {
public:
    explicit CommandDispatcher(ShardedLRUCache& cache) : cache_(cache) {}

    void dispatch(const std::vector<std::string_view>& parse_result, std::string& out_buf) {
        if (parse_result.size() == 0) return;
        if      (cmp(parse_result[0], "SET"))         deal_with_SET       (parse_result, out_buf);
        else if (cmp(parse_result[0], "GET"))         deal_with_GET       (parse_result, out_buf);
        else if (cmp(parse_result[0], "DEL"))         deal_with_DEL       (parse_result, out_buf);
        else if (cmp(parse_result[0], "PING"))        deal_with_PING      (parse_result, out_buf);
        else if (cmp(parse_result[0], "EXPIRE"))      deal_with_EXPIRE    (parse_result, out_buf);
        else if (cmp(parse_result[0], "PEXPIREAT"))   deal_with_PEXPIREAT (parse_result, out_buf);
        else if (cmp(parse_result[0], "TTL"))         deal_with_TTL       (parse_result, out_buf);
        else                                    deal_with_UNKNOWN   (out_buf);
    }
private:
    ShardedLRUCache& cache_;

    bool cmp(const std::string_view src, const std::string_view& target) {
        if (src.size() != target.size()) {
            return false;
        }
        for (std::size_t i = 0; i < src.size(); ++i) {
            if (src[i] >= 'a' && src[i] <= 'z') {
                if (src[i] + 'A' - 'a' == target[i]) continue;
                else return false;
            } else if (src[i] >= 'A' && src[i] <= 'Z') {
                if (src[i] == target[i]) continue;
                else return false;
            } else {
                return false;
            }
        }
        return true;
    }

    // count string length and append it to out_buf as "$<length>\r\n<string>\r\n"
    void append_str(const std::string_view str, std::string& out_buf) {
        std::size_t len = str.size();
        char buf[32];
        auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), len);
        if (ec == std::errc{}) {
            out_buf.push_back('$');
            out_buf.append(buf, static_cast<std::size_t>(ptr - buf));
            out_buf.append("\r\n");
            out_buf.append(str);
            out_buf.append("\r\n");
        }
    }

    std::optional<std::int64_t> parse_time(const std::string_view str, std::string& out_buf) {
        std::int64_t val = 0;
        auto [ptr, ec] = std::from_chars(str.data(), str.data() + str.size(), val);
        if (ec != std::errc{} || ptr != str.data() + str.size()) {
            out_buf.append("-ERR value is not an integer or out of range\r\n");
            return std::nullopt;
        }
        return val;
    }

    void deal_with_PING(const std::vector<std::string_view>& args, std::string& out_buf) {
        if (args.size() == 1) {
            out_buf.append("+PONG\r\n");
            return;
        } else if (args.size() == 2) {
            append_str(args[1], out_buf);
        } else {
            out_buf.append("-ERR wrong number of arguments\r\n");
        }
    }

    void deal_with_SET(const std::vector<std::string_view>& args, std::string& out_buf) {
        if (args.size() < 3) {
            out_buf.append("-ERR wrong number of arguments\r\n");
            return;
        }

        if (args.size() > 5 || args.size() == 4) {
            out_buf.append("-ERR syntax error\r\n");
            return;
        }

        if (args.size() == 5) {
            auto time = std::chrono::system_clock::now().time_since_epoch();
            auto now = std::chrono::duration_cast<std::chrono::milliseconds>(time).count();

            if (cmp(args[3], "EX")) {
                auto val = parse_time(args[4], out_buf);
                if (val == std::nullopt) return;
                if (*val <= 0 || *val > INT64_MAX / 1000 || *val * 1000 > INT64_MAX - now) {
                    out_buf.append("-ERR invalid expire time\r\n");
                    return;
                }
                cache_.set_with_ttl_ms(std::string(args[1]), std::string(args[2]), *val * 1000);
                out_buf.append("+OK\r\n");
            } else if (cmp(args[3], "PX")) {
                auto val = parse_time(args[4], out_buf);
                if (val == std::nullopt) return;
                if (*val <= 0 || *val > INT64_MAX - now) {
                    out_buf.append("-ERR invalid expire time\r\n");
                    return;
                }
                cache_.set_with_ttl_ms(std::string(args[1]), std::string(args[2]), *val);
                out_buf.append("+OK\r\n");
            } else if (cmp(args[3], "PXAT")) {
                auto val = parse_time(args[4], out_buf);
                if (val == std::nullopt) return;
                if (*val <= 0) {
                    out_buf.append("-ERR invalid expire time\r\n");
                    return;
                }
                cache_.set(std::string(args[1]), std::string(args[2]), *val);
                out_buf.append("+OK\r\n");
            } else {
                out_buf.append("-ERR syntax error\r\n");
                return;
            }
        } else {
            cache_.set(std::string(args[1]), std::string(args[2]));
            out_buf.append("+OK\r\n");
        }
    }

    void deal_with_GET(const std::vector<std::string_view>& args, std::string& out_buf) {
        if (args.size() != 2) {
            out_buf.append("-ERR wrong number of arguments\r\n");
            return;
        }
        auto result = cache_.get(args[1]);
        if (result == std::nullopt) {
            out_buf.append("$-1\r\n");
            return;
        }
        append_str(*result, out_buf);
    }

    void deal_with_DEL(const std::vector<std::string_view>& args, std::string& out_buf) {
        if (args.size() < 2) {
            out_buf.append("-ERR wrong number of arguments\r\n");
            return;
        }
        int count = 0;
        for (auto str = args.begin() + 1; str != args.end(); ++str) {
            if (cache_.del(*str)) count++;
        }
        char buf[32];
        auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), count);
        if (ec == std::errc{}) {
            out_buf.push_back(':');
            out_buf.append(buf, static_cast<std::size_t>(ptr - buf));
            out_buf.append("\r\n");
        }
    }

    void deal_with_EXPIRE(const std::vector<std::string_view>& args, std::string& out_buf) {
        if (args.size() != 3) {
            out_buf.append("-ERR wrong number of arguments\r\n");
            return;
        }

        auto time = std::chrono::system_clock::now().time_since_epoch();
        auto now = std::chrono::duration_cast<std::chrono::milliseconds>(time).count();
        auto val = parse_time(args[2], out_buf);
        if (val == std::nullopt) return;
        if (*val <= 0) {
            if (cache_.expire(args[1], 0)) {
                out_buf.append(":1\r\n");
                return;
            }
            out_buf.append(":0\r\n");
            return;
        }
        if (*val > INT64_MAX / 1000 || *val * 1000 > INT64_MAX - now) {
            out_buf.append("-ERR invalid expire time\r\n");
            return;
        }
        if (cache_.expire(args[1], now + *val * 1000)) {
            out_buf.append(":1\r\n");
            return;
        }
        out_buf.append(":0\r\n");
    }

    void deal_with_PEXPIREAT(const std::vector<std::string_view>& args, std::string& out_buf) {
        if (args.size() != 3) {
            out_buf.append("-ERR wrong number of arguments\r\n");
            return;
        }

        auto val = parse_time(args[2], out_buf);
        if (val == std::nullopt) return;
        if (cache_.expire(args[1], *val)) {
            out_buf.append(":1\r\n");
            return;
        }
        out_buf.append(":0\r\n");
    }

    void deal_with_TTL(const std::vector<std::string_view>& args, std::string& out_buf) {
        if (args.size() != 2) {
            out_buf.append("-ERR wrong number of arguments\r\n");
            return;
        }

        std::int64_t ttl = cache_.ttl(args[1]);
        if (ttl == -1) {
            out_buf.append(":-1\r\n");
            return;
        }
        if (ttl == -2) {
            out_buf.append(":-2\r\n");
            return;
        }
        char buf[32];
        auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), ttl / 1000);
        if (ec == std::errc{}) {
            out_buf.push_back(':');
            out_buf.append(buf, static_cast<std::size_t>(ptr - buf));
            out_buf.append("\r\n");
        }
    }

    void deal_with_UNKNOWN(std::string& out_buf) {
        out_buf.append("-ERR unknown command\r\n");
        return;
    }
};