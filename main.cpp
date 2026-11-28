#include <iostream>
#include "parse_set_command.hpp"

int main() {
    std::string line;
    while (std::getline(std::cin, line)) {
        auto command = parseSETcommand(line);
        if (command) {
            std::cout << "Parsed SET command: KEY = " << command->KEY << ", VALUE = " << command->VALUE << "\n";
        } else {
            std::cout << "Invalid SET command\n";
        }
    }
}