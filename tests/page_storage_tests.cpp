#include "page_storage.hpp"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

class TemporaryDatabase {
public:
    TemporaryDatabase() {
        const auto stamp =
            std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path()
            / ("page-storage-test-" + std::to_string(stamp) + ".db");
        std::filesystem::remove(path_);
    }
    ~TemporaryDatabase() { std::filesystem::remove(path_); }
    const std::filesystem::path& path() const { return path_; }

private:
    std::filesystem::path path_;
};

void require(bool condition, const std::string& message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

template <typename Exception, typename Function>
void require_throws(Function&& function, const std::string& message) {
    try {
        function();
    } catch (const Exception&) {
        return;
    }
    throw std::runtime_error(message);
}

void test_creation_allocation_and_zero_initialization() {
    TemporaryDatabase database;
    mini_kv::PageStorage storage(database.path());
    require(std::filesystem::file_size(database.path()) == mini_kv::kPageSize,
            "new database does not contain exactly its header page");
    require(storage.page_count() == 0, "new database should contain no data pages");

    const auto first_page = storage.allocate_page();
    const auto second_page = storage.allocate_page();
    require(first_page == 1 && second_page == 2,
            "allocated page IDs were not sequential");
    require(storage.page_count() == 2, "page count did not track allocations");

    const auto first_contents = storage.read_page(first_page);
    const auto second_contents = storage.read_page(second_page);
    for (const auto byte : first_contents.bytes) {
        require(byte == std::byte{0}, "newly allocated page was not zeroed");
    }
    for (const auto byte : second_contents.bytes) {
        require(byte == std::byte{0}, "newly allocated page was not zeroed");
    }
}

void test_page_io_and_persistence_after_reopen() {
    TemporaryDatabase database;
    mini_kv::Page expected{};
    expected.bytes[0] = std::byte{0x42};
    expected.bytes[mini_kv::kPageSize - 1] = std::byte{0xA5};
    {
        mini_kv::PageStorage storage(database.path());
        const auto page_id = storage.allocate_page();
        storage.write_page(page_id, expected);
        storage.sync();
        require(storage.read_page(page_id).bytes == expected.bytes,
                "page did not round-trip");
    }
    {
        mini_kv::PageStorage storage(database.path());
        require(storage.page_count() == 1, "allocation did not persist across reopen");
        require(storage.read_page(1).bytes == expected.bytes,
                "page contents did not persist across reopen");
    }
}

void test_multiple_page_operations() {
    TemporaryDatabase database;
    mini_kv::PageStorage storage(database.path());
    std::vector<mini_kv::PageId> page_ids;
    for (unsigned int value = 1; value <= 8; ++value) {
        const auto page_id = storage.allocate_page();
        page_ids.push_back(page_id);
        mini_kv::Page page{};
        page.bytes[0] = static_cast<std::byte>(value);
        storage.write_page(page_id, page);
    }
    require(storage.page_count() == page_ids.size(),
            "multiple allocation count is incorrect");
    for (std::size_t index = 0; index < page_ids.size(); ++index) {
        const auto page = storage.read_page(page_ids[index]);
        require(page.bytes[0] == static_cast<std::byte>(index + 1),
                "page contents were mixed across page IDs");
    }
}

void test_invalid_page_ids() {
    TemporaryDatabase database;
    mini_kv::PageStorage storage(database.path());
    const mini_kv::Page page{};
    require_throws<std::out_of_range>(
        [&] { (void)storage.read_page(0); },
        "page ID zero should not be readable as a data page");
    require_throws<std::out_of_range>(
        [&] { storage.write_page(1, page); },
        "unallocated page should not be writable");
    (void)storage.allocate_page();
    require_throws<std::out_of_range>(
        [&] { (void)storage.read_page(2); },
        "page beyond the allocation range should not be readable");
}

void test_header_and_file_corruption() {
    TemporaryDatabase bad_magic;
    {
        mini_kv::PageStorage storage(bad_magic.path());
    }
    {
        std::fstream file(bad_magic.path(),
                          std::ios::binary | std::ios::in | std::ios::out);
        file.seekp(0);
        file.put('X');
    }
    require_throws<std::runtime_error>(
        [&] { mini_kv::PageStorage storage(bad_magic.path()); },
        "corrupted header signature was accepted");

    TemporaryDatabase bad_checksum;
    {
        mini_kv::PageStorage storage(bad_checksum.path());
    }
    {
        std::fstream file(bad_checksum.path(),
                          std::ios::binary | std::ios::in | std::ios::out);
        file.seekp(16);
        file.put('\0');
    }
    require_throws<std::runtime_error>(
        [&] { mini_kv::PageStorage storage(bad_checksum.path()); },
        "corrupted header checksum was accepted");

    TemporaryDatabase unsupported_version;
    {
        mini_kv::PageStorage storage(unsupported_version.path());
    }
    {
        std::fstream file(unsupported_version.path(),
                          std::ios::binary | std::ios::in | std::ios::out);
        file.seekp(8);
        file.put('\x02');
    }
    require_throws<std::runtime_error>(
        [&] { mini_kv::PageStorage storage(unsupported_version.path()); },
        "unsupported format version was accepted");

    TemporaryDatabase truncated;
    {
        mini_kv::PageStorage storage(truncated.path());
        (void)storage.allocate_page();
    }
    std::filesystem::resize_file(truncated.path(), mini_kv::kPageSize + 1);
    require_throws<std::runtime_error>(
        [&] { mini_kv::PageStorage storage(truncated.path()); },
        "file ending in a partial page was accepted");

    TemporaryDatabase short_header;
    {
        std::ofstream file(short_header.path(), std::ios::binary);
        file.write("MINI", 4);
    }
    require_throws<std::runtime_error>(
        [&] { mini_kv::PageStorage storage(short_header.path()); },
        "truncated header page was accepted");

    TemporaryDatabase directory_path;
    std::filesystem::create_directory(directory_path.path());
    require_throws<std::system_error>(
        [&] { mini_kv::PageStorage storage(directory_path.path()); },
        "directory path was accepted as a database file");
    std::filesystem::remove(directory_path.path());
}

void test_thread_serialized_allocations() {
    TemporaryDatabase database;
    mini_kv::PageStorage storage(database.path());
    constexpr unsigned int thread_count = 4;
    constexpr unsigned int pages_per_thread = 8;
    std::atomic<bool> failed = false;
    std::vector<std::thread> threads;

    for (unsigned int thread = 0; thread < thread_count; ++thread) {
        threads.emplace_back([thread, &storage, &failed] {
            try {
                for (unsigned int index = 0; index < pages_per_thread; ++index) {
                    const auto page_id = storage.allocate_page();
                    mini_kv::Page page{};
                    page.bytes[0] = static_cast<std::byte>(thread + 1);
                    storage.write_page(page_id, page);
                    if (storage.read_page(page_id).bytes[0]
                        != static_cast<std::byte>(thread + 1)) {
                        failed = true;
                    }
                }
            } catch (...) {
                failed = true;
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    require(!failed, "concurrent page operations failed");
    require(storage.page_count() == thread_count * pages_per_thread,
            "concurrent allocation lost or duplicated page IDs");
}

} // namespace

int main() {
    try {
        test_creation_allocation_and_zero_initialization();
        test_page_io_and_persistence_after_reopen();
        test_multiple_page_operations();
        test_invalid_page_ids();
        test_header_and_file_corruption();
        test_thread_serialized_allocations();
    } catch (const std::exception& error) {
        std::cerr << "Page storage test failure: " << error.what() << '\n';
        return 1;
    }
    std::cout << "All page storage tests passed\n";
    return 0;
}
