#include "parse_set_command.hpp"

std::optional<SET_command> parseSETcommand(std::string_view line) {
    if (!line.starts_with("SET ")) {
        return std::nullopt;
    }
    line.remove_prefix(4);

    auto space_pos = line.find(' ');
    if (space_pos == std::string_view::npos || space_pos == 0 || space_pos + 1 >= line.size()) {
        return std::nullopt;
    }
    return SET_command{line.substr(0, space_pos), line.substr(space_pos + 1)};
}