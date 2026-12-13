#pragma once
#include <optional>
#include <string_view>

struct SET_command {
    std::string_view KEY;
    std::string_view VALUE;
};

std::optional<SET_command> parseSETcommand(std::string_view line);