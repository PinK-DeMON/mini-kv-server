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
#include "async_aof_logger.hpp"

class CommandDispatcher {
public:
    explicit CommandDispatcher(ShardedLRUCache& cache, AsyncAofLogger* aof = nullptr) : cache_(cache), aof_(aof) {}

    void dispatch(const std::vector<std::string_view>& parse_result, std::string& out_buf) {
        if (parse_result.size() == 0) return;
        if      (cmp(parse_result[0], "SET"))         deal_with_SET       (parse_result, out_buf);
        else if (cmp(parse_result[0], "GET"))         deal_with_GET       (parse_result, out_buf);
        else if (cmp(parse_result[0], "DEL"))         deal_with_DEL       (parse_result, out_buf);
        else if (cmp(parse_result[0], "PING"))        deal_with_PING      (parse_result, out_buf);
        else if (cmp(parse_result[0], "EXPIRE"))      deal_with_EXPIRE    (parse_result, out_buf);
        else if (cmp(parse_result[0], "PEXPIREAT"))   deal_with_PEXPIREAT (parse_result, out_buf);
        else if (cmp(parse_result[0], "TTL"))         deal_with_TTL       (parse_result, out_buf);
        else                                          deal_with_UNKNOWN   (out_buf);
    }
private:
    ShardedLRUCache& cache_;
    AsyncAofLogger* aof_ = nullptr;
    std::string aof_buf_;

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

    // 解析时间参数（EX / PX / PXAT / EXPIRE / PEXPIREAT）
    // 解析成功则返回对应的时间参数，失败时返回 std::nullopt 并将错误信息写入 out_buf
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
        // 过滤不合法的参数数量
        if (args.size() < 3) {
            out_buf.append("-ERR wrong number of arguments\r\n");
            return;
        }

        if (args.size() > 5 || args.size() == 4) {
            out_buf.append("-ERR syntax error\r\n");
            return;
        }

        std::optional<std::int64_t> expire_at = std::nullopt;
        // 命令参数数量合法且包含过期时间
        if (args.size() == 5) {
            auto time = std::chrono::system_clock::now().time_since_epoch();
            auto now = std::chrono::duration_cast<std::chrono::milliseconds>(time).count();
            // 相对时间戳，单位秒
            if (cmp(args[3], "EX")) {
                auto val = parse_time(args[4], out_buf);
                if (val == std::nullopt) return;
                if (*val <= 0 || *val > INT64_MAX / 1000 || *val * 1000 > INT64_MAX - now) {
                    out_buf.append("-ERR invalid expire time\r\n");
                    return;
                }
                // cache_.set_with_ttl_ms(std::string(args[1]), std::string(args[2]), *val * 1000);
                expire_at = now + *val * 1000;
            }
            // 相对时间戳，单位毫秒
            else if (cmp(args[3], "PX")) {
                auto val = parse_time(args[4], out_buf);
                if (val == std::nullopt) return;
                if (*val <= 0 || *val > INT64_MAX - now) {
                    out_buf.append("-ERR invalid expire time\r\n");
                    return;
                }
                // cache_.set_with_ttl_ms(std::string(args[1]), std::string(args[2]), *val);
                expire_at = now + *val;
            }
            // 绝对时间戳，单位毫秒
            else if (cmp(args[3], "PXAT")) {
                auto val = parse_time(args[4], out_buf);
                if (val == std::nullopt) return;
                if (*val <= 0) {
                    out_buf.append("-ERR invalid expire time\r\n");
                    return;
                }
                // cache_.set(std::string(args[1]), std::string(args[2]), *val);
                expire_at = *val;
            } else {
                out_buf.append("-ERR syntax error\r\n");
                return;
            }
        } 

        // 未开启持久化
        if (aof_ == nullptr) {
            cache_.set(std::string(args[1]), std::string(args[2]), expire_at);
            out_buf.append("+OK\r\n");
        }
        // 已开启持久化
        else {
            if (aof_->has_error()) {
                out_buf.append("-ERR AOF background write error\r\n");
                return;
            }
            // 不存在过期时间参数 -> 永不过期
            if (!expire_at.has_value()) {
                aof_buf_.clear();
                aof_buf_.append("*3\r\n$3\r\nSET\r\n"); // SET
                append_str(args[1], aof_buf_);          // key
                append_str(args[2], aof_buf_);          // value
            }
            // 存在时间参数
            else {
                aof_buf_.clear();
                aof_buf_.append("*5\r\n$3\r\nSET\r\n"); // SET
                append_str(args[1], aof_buf_);          // key
                append_str(args[2], aof_buf_);          // value
                append_str("PXAT", aof_buf_);           // PXAT
                char buf[32];
                auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), *expire_at);
                if (ec == std::errc{}) {
                    append_str(std::string_view(buf, static_cast<std::size_t>(ptr - buf)), aof_buf_);
                }                                       // time(absolute, ms)
            }
            auto key = std::string(args[1]);
            auto val = std::string(args[2]);
            // 持锁状态下执行 set 并写入 aof 文件
            bool no_error = cache_.with_lock(args[1], [&](LRUCache& shard) {
                if (aof_->has_error()) return false;
                // WAL 预写日志，日志成功写入再执行实际的 set 操作
                if (aof_->append(aof_buf_)) {
                    shard.set(std::move(key), std::move(val), expire_at);
                    return true;
                }
                return false;
            });

            out_buf.append(no_error ? "+OK\r\n" : "-ERR AOF background write error\r\n");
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
        // 非法参数数量
        if (args.size() < 2) {
            out_buf.append("-ERR wrong number of arguments\r\n");
            return;
        }

        int count = 0;
        if (aof_ == nullptr) {
            for (auto str = args.begin() + 1; str != args.end(); ++str) {
                if (cache_.del(*str)) count++;
            }            
        } else {
            if (aof_->has_error()) {
                out_buf.append("-ERR AOF background write error\r\n");
                return;
            }
            for (auto str = args.begin() + 1; str != args.end(); ++str) {
                // 先拼接删除命令，然后在持锁状态下判断是否需要写入 AOF
                aof_buf_.clear();
                aof_buf_.append("*2\r\n$3\r\nDEL\r\n");
                append_str(*str, aof_buf_);

                bool no_error = cache_.with_lock(*str, [&](LRUCache& shard) {
                    if (aof_->has_error()) return false;
                    if (shard.ttl(*str) == -2) return true;
                    if (aof_->append(aof_buf_)) {
                        shard.del(*str);
                        count++;
                        return true;
                    }
                    return false;
                });

                if (!no_error) {
                    out_buf.append("-ERR AOF background write error\r\n");
                    return;
                }
            }
        }

        // 转换并输出最终删除的数量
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

        if (*val > 0 && (*val > INT64_MAX / 1000 || *val * 1000 > INT64_MAX - now)) {
            out_buf.append("-ERR invalid expire time\r\n");
            return;
        }

        std::int64_t expire_at = (*val > 0 ? now + *val * 1000 : 0);

        if (aof_ == nullptr) {
            if (cache_.expire(args[1], expire_at)) {
                out_buf.append(":1\r\n");
                return;
            }
            out_buf.append(":0\r\n");
        } else {
            if (aof_->has_error()) {
                out_buf.append("-ERR AOF background write error\r\n");
                return;
            }
            // 预先写入格式化命令
            aof_buf_.clear();
            char buf[32];
            auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), expire_at);
            aof_buf_.append("*3\r\n$9\r\nPEXPIREAT\r\n");   // PEXPIREAT
            append_str(args[1], aof_buf_);                  // key
            if (ec == std::errc{}) {                        // time
                append_str(std::string_view(buf, static_cast<std::size_t>(ptr - buf)), aof_buf_);   
            }
            
            bool ok = false;
            bool no_error = cache_.with_lock(args[1], [&](LRUCache& shard) {
                if (aof_->has_error()) return false;
                if (shard.ttl(args[1]) == -2) return true;
                if (aof_->append(aof_buf_)) {
                    shard.expire(args[1], expire_at);
                    ok = true;
                    return true;
                }
                return false;
            });

            if (!no_error) {
                out_buf.append("-ERR AOF background write error\r\n");
                return;
            }

            out_buf.append(ok ? ":1\r\n" : ":0\r\n");
        }
    }

    void deal_with_PEXPIREAT(const std::vector<std::string_view>& args, std::string& out_buf) {
        if (args.size() != 3) {
            out_buf.append("-ERR wrong number of arguments\r\n");
            return;
        }

        auto expire_at = parse_time(args[2], out_buf);
        if (expire_at == std::nullopt) return;

        if (aof_ == nullptr) {
            if (cache_.expire(args[1], *expire_at)) {
                out_buf.append(":1\r\n");
                return;
            }
            out_buf.append(":0\r\n");
        } else {
            if (aof_->has_error()) {
                out_buf.append("-ERR AOF background write error\r\n");
                return;
            }
            // 预先写入格式化命令
            aof_buf_.clear();
            char buf[32];
            auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), *expire_at);
            aof_buf_.append("*3\r\n$9\r\nPEXPIREAT\r\n");   // PEXPIREAT
            append_str(args[1], aof_buf_);                  // key
            if (ec == std::errc{}) {                        // time
                append_str(std::string_view(buf, static_cast<std::size_t>(ptr - buf)), aof_buf_);   
            }
            
            bool ok = false;
            bool no_error = cache_.with_lock(args[1], [&](LRUCache& shard) {
                if (aof_->has_error()) return false;
                if (shard.ttl(args[1]) == -2) return true;
                if (aof_->append(aof_buf_)) {
                    shard.expire(args[1], *expire_at);
                    ok = true;
                    return true;
                }
                return false;
            });

            if (!no_error) {
                out_buf.append("-ERR AOF background write error\r\n");
                return;
            }

            out_buf.append(ok ? ":1\r\n" : ":0\r\n");
        }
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