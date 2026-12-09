#pragma once

#include <string_view>
#include <utility>
#include <cstdint>
#include <vector>
#include <charconv>
#include <optional>

static constexpr std::size_t kMaxArgs = 1024;
static constexpr std::size_t kMaxHeaderLineLen = 64;
static constexpr std::size_t kMaxBulkSize = 1024 * 1024;

enum class ParseStatus {
    Failure,
    NeedMore,
    Success,
};

struct ParseResult {
    ParseStatus status = ParseStatus::Failure;
    std::size_t consumed = 0;
};

class RespParser {
public:
    // input 是整个未处理缓冲区的视图，out_args 是调用方复用的解析结果数组
    static ParseResult parse(std::string_view input, std::vector<std::string_view>& out_args) {
        out_args.clear();
        std::size_t pos = 0;

        auto fail = [&out_args]() -> ParseResult {
            out_args.clear();
            return {ParseStatus::Failure, 0};
        };

        auto need_more = [&out_args]() -> ParseResult {
            out_args.clear();
            return {ParseStatus::NeedMore, 0};
        };
        
        auto deal_with_header = [&fail, &need_more, input, &pos](std::size_t& num, std::size_t min_val, std::size_t max_val) -> std::optional<ParseResult> {
            std::size_t curr_pos = pos;
            pos = input.find("\r\n", pos);
            if (pos == std::string_view::npos) {
                if (input.size() - curr_pos > kMaxHeaderLineLen) {
                    return fail();
                } else {
                    return need_more();
                }
            } else if (pos - curr_pos > kMaxHeaderLineLen) {
                return fail();
            }

            auto [ptr, ec] = std::from_chars(input.data() + curr_pos, input.data() + pos, num);
            // illegal input
            if (ec != std::errc{} || ptr != input.data() + pos || num < min_val || num > max_val) {
                return fail();
            }
            return std::nullopt;
        };

        // 解析起始符号 *
        if (input.empty()) {
            return need_more();
        }
        if (input[0] != '*') {
            return fail();
        }
        pos++;

        // 解析参数数量
        std::size_t num = 0;
        std::optional<ParseResult> header_res = deal_with_header(num, 1, kMaxArgs);
        if (header_res != std::nullopt) {
            return *header_res;
        }
        // 参数数量合法，开始解析参数
        out_args.reserve(num);
        for (std::size_t i = 0; i < num; ++i) {
            // 解析参数长度
            pos += 2;
            if (pos >= input.size()) {
                return need_more();
            }
            if (input[pos] != '$') {
                return fail();
            }
            pos++;  // skip '$'
            
            std::size_t len = 0;
            header_res = deal_with_header(len, 0, kMaxBulkSize);
            if (header_res != std::nullopt) {
                return *header_res;
            }
            
            // 解析参数内容
            if (pos + 2 + len + 2 > input.size()) {
                return need_more();
            }
            // 检查参数末尾格式
            pos += 2;
            if (input[pos + len] != '\r' || input[pos + len + 1] != '\n') {
                return fail();
            }
            out_args.emplace_back(input.substr(pos, len));
            pos += len;
        }
        return {ParseStatus::Success, pos + 2};
    }
};