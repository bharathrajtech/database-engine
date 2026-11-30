#include "kv_store.hpp"

#include <cctype>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

int hex_digit(char character) {
    if (character >= '0' && character <= '9') {
        return character - '0';
    }
    const auto lower = static_cast<char>(
        std::tolower(static_cast<unsigned char>(character)));
    if (lower >= 'a' && lower <= 'f') {
        return lower - 'a' + 10;
    }
    return -1;
}

std::string decode_hex(std::string_view encoded) {
    if (encoded == "-") {
        return {};
    }
    if (encoded.size() % 2 != 0) {
        throw std::invalid_argument("hex input must contain an even number of digits");
    }
    std::string decoded;
    decoded.reserve(encoded.size() / 2);
    for (std::size_t i = 0; i < encoded.size(); i += 2) {
        const int high = hex_digit(encoded[i]);
        const int low = hex_digit(encoded[i + 1]);
        if (high < 0 || low < 0) {
            throw std::invalid_argument("input contains a non-hexadecimal character");
        }
        decoded.push_back(static_cast<char>((high << 4) | low));
    }
    return decoded;
}

std::string encode_hex(std::string_view value) {
    constexpr char digits[] = "0123456789abcdef";
    if (value.empty()) {
        return "-";
    }
    std::string encoded;
    encoded.reserve(value.size() * 2);
    for (const unsigned char byte : value) {
        encoded.push_back(digits[byte >> 4U]);
        encoded.push_back(digits[byte & 0x0fU]);
    }
    return encoded;
}

std::vector<std::string> split_line(const std::string& line) {
    std::vector<std::string> tokens;
    std::size_t position = 0;
    while (position < line.size()) {
        position = line.find_first_not_of(" \t\r", position);
        if (position == std::string::npos) {
            break;
        }
        const auto end = line.find_first_of(" \t\r", position);
        tokens.push_back(line.substr(position, end - position));
        if (end == std::string::npos) {
            break;
        }
        position = end + 1;
    }
    return tokens;
}

void print_usage(std::ostream& output) {
    output << "Usage: kvstore <database-file>\n"
           << "Commands (one per line):\n"
           << "  PUT <hex-key|-> <hex-value|->\n"
           << "  GET <hex-key|->\n"
           << "  DELETE <hex-key|->\n"
           << "  QUIT\n"
           << "Use '-' to represent an empty key or value.\n";
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        print_usage(std::cerr);
        return 2;
    }

    try {
        mini_kv::Store store(argv[1]);
        std::string line;
        while (std::getline(std::cin, line)) {
            try {
                const auto tokens = split_line(line);
                if (tokens.empty()) {
                    continue;
                }
                if (tokens[0] == "QUIT" && tokens.size() == 1) {
                    return 0;
                }
                if (tokens[0] == "PUT" && tokens.size() == 3) {
                    store.put(decode_hex(tokens[1]), decode_hex(tokens[2]));
                    std::cout << "OK\n";
                } else if (tokens[0] == "GET" && tokens.size() == 2) {
                    const auto value = store.get(decode_hex(tokens[1]));
                    if (value) {
                        std::cout << "VALUE " << encode_hex(*value) << '\n';
                    } else {
                        std::cout << "NOT_FOUND\n";
                    }
                } else if (tokens[0] == "DELETE" && tokens.size() == 2) {
                    std::cout << (store.erase(decode_hex(tokens[1]))
                                      ? "DELETED\n"
                                      : "NOT_FOUND\n");
                } else {
                    std::cerr << "ERROR invalid command or argument count\n";
                }
            } catch (const std::exception& error) {
                std::cerr << "ERROR " << error.what() << '\n';
            }
        }
    } catch (const std::exception& error) {
        std::cerr << "ERROR " << error.what() << '\n';
        return 1;
    }
    return 0;
}
