#include "page_storage.hpp"

#include <iostream>
#include <stdexcept>
#include <string>

int main(int argc, char** argv) {
    if (argc != 3) {
        std::cerr << "Usage: page_storage_process_probe <write|read> <database>\n";
        return 2;
    }

    try {
        mini_kv::PageStorage storage(argv[2]);
        const std::string mode(argv[1]);
        if (mode == "write") {
            const auto page_id = storage.allocate_page();
            if (page_id != 1) {
                throw std::runtime_error("expected first allocated page ID to be 1");
            }
            mini_kv::Page page{};
            page.bytes[0] = std::byte{0x5A};
            page.bytes[mini_kv::kPageSize - 1] = std::byte{0xC3};
            storage.write_page(page_id, page);
            storage.sync();
        } else if (mode == "read") {
            if (storage.page_count() != 1) {
                throw std::runtime_error("page allocation did not persist");
            }
            const auto page = storage.read_page(1);
            if (page.bytes[0] != std::byte{0x5A}
                || page.bytes[mini_kv::kPageSize - 1] != std::byte{0xC3}) {
                throw std::runtime_error("page contents did not persist");
            }
        } else {
            throw std::invalid_argument("mode must be write or read");
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
