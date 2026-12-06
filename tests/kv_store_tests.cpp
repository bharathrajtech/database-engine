#include "kv_store.hpp"

#include <chrono>
#include <cstdint>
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
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path()
            / ("mini-kv-test-" + std::to_string(stamp) + ".db");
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

void test_insert_update_and_missing() {
    TemporaryDatabase database;
    {
        mini_kv::Store store(database.path());
        store.put("alpha", "one");
        require(store.get("alpha") == "one", "inserted value was not retrieved");
        store.put("alpha", "two");
        require(store.get("alpha") == "two", "duplicate key did not update");
        require(!store.get("missing"), "missing key returned a value");
    }
    {
        mini_kv::Store store(database.path());
        require(store.get("alpha") == "two", "value did not survive reopen");
    }
}

void test_delete() {
    TemporaryDatabase database;
    {
        mini_kv::Store store(database.path());
        store.put("key", "value");
        require(store.erase("key"), "existing key was not deleted");
        require(!store.get("key"), "deleted key is still present");
        require(!store.erase("key"), "deleting a missing key should return false");
        require(!store.erase("absent"), "deleting a nonexistent key should return false");
    }
    {
        mini_kv::Store store(database.path());
        require(!store.get("key"), "deletion did not survive reopen");
    }
}

void test_empty_and_binary_data() {
    TemporaryDatabase database;
    const std::string binary_key{"\0\xff\x10", 3};
    const std::string binary_value{"\xff\0\x80\x01", 4};
    {
        mini_kv::Store store(database.path());
        store.put("", "");
        store.put(binary_key, binary_value);
        store.put("other", "value");
    }
    {
        mini_kv::Store store(database.path());
        require(store.get("") == "", "empty key/value did not round-trip");
        require(store.get(binary_key) == binary_value, "binary data did not round-trip");
        require(store.get("other") == "value", "multiple record replay failed");
    }
}

void test_corruption_is_rejected() {
    TemporaryDatabase database;
    {
        std::ofstream file(database.path(), std::ios::binary);
        file << "not a database";
    }
    bool rejected = false;
    try {
        mini_kv::Store store(database.path());
    } catch (const std::runtime_error& error) {
        rejected = std::string(error.what()).find("corrupt database")
            != std::string::npos;
    }
    require(rejected, "corrupt database was not rejected deterministically");

    TemporaryDatabase truncated;
    std::uintmax_t valid_prefix_size = 0;
    {
        mini_kv::Store store(truncated.path());
        store.put("keep", "committed");
        valid_prefix_size = std::filesystem::file_size(truncated.path());
        store.put("tail", "incomplete");
    }
    std::filesystem::resize_file(
        truncated.path(), std::filesystem::file_size(truncated.path()) - 1);
    {
        mini_kv::Store store(truncated.path());
        require(store.get("keep") == "committed",
                "recovery lost a complete record before the partial tail");
        require(!store.get("tail"), "recovery applied an incomplete record");
    }
    require(std::filesystem::file_size(truncated.path()) == valid_prefix_size,
            "recovery did not truncate the incomplete final record");

    TemporaryDatabase damaged;
    {
        mini_kv::Store store(damaged.path());
        store.put("key", "value");
    }
    {
        std::fstream file(damaged.path(),
                          std::ios::binary | std::ios::in | std::ios::out);
        file.seekp(17);
        file.put('K');
    }
    rejected = false;
    try {
        mini_kv::Store store(damaged.path());
    } catch (const std::runtime_error& error) {
        rejected = std::string(error.what()).find("checksum mismatch")
            != std::string::npos;
    }
    require(rejected, "modified record was not rejected by checksum validation");
}

void test_interrupted_header_recovery() {
    TemporaryDatabase database;
    {
        std::ofstream file(database.path(), std::ios::binary);
        file.write("MINI", 4);
    }
    {
        mini_kv::Store store(database.path());
        require(!store.get("anything"), "newly recovered database is not empty");
    }
    require(std::filesystem::file_size(database.path()) == 8,
            "interrupted header was not replaced with the complete header");
}

void test_database_size_limit() {
    constexpr std::uintmax_t max_database_size = 32ULL * 1024ULL * 1024ULL;

    TemporaryDatabase oversized;
    {
        std::ofstream file(oversized.path(), std::ios::binary);
    }
    std::filesystem::resize_file(oversized.path(), max_database_size + 1);
    bool rejected = false;
    try {
        mini_kv::Store store(oversized.path());
    } catch (const std::length_error&) {
        rejected = true;
    }
    require(rejected, "database above 32 MiB was not rejected on open");

    TemporaryDatabase at_limit;
    mini_kv::Store store(at_limit.path());
    std::filesystem::resize_file(at_limit.path(), max_database_size);
    rejected = false;
    try {
        store.put("key", "value");
    } catch (const std::length_error&) {
        rejected = true;
    }
    require(rejected, "write that exceeds the 32 MiB limit was not rejected");
    require(!store.get("key"), "rejected write changed the in-memory map");
}

void test_thread_serialized_access() {
    TemporaryDatabase database;
    constexpr int thread_count = 4;
    constexpr int writes_per_thread = 25;
    {
        mini_kv::Store store(database.path());
        std::vector<std::thread> writers;
        for (int thread = 0; thread < thread_count; ++thread) {
            writers.emplace_back([thread, &store] {
                for (int write = 0; write < writes_per_thread; ++write) {
                    const auto key = "thread-" + std::to_string(thread)
                        + "-write-" + std::to_string(write);
                    store.put(key, "value");
                    store.put("shared", std::to_string(thread));
                }
            });
        }
        for (auto& writer : writers) {
            writer.join();
        }
        for (int thread = 0; thread < thread_count; ++thread) {
            for (int write = 0; write < writes_per_thread; ++write) {
                const auto key = "thread-" + std::to_string(thread)
                    + "-write-" + std::to_string(write);
                require(store.get(key) == "value", "concurrent PUT lost a key");
            }
        }
        require(store.get("shared").has_value(),
                "concurrent updates lost the shared key");
    }
    {
        mini_kv::Store store(database.path());
        require(store.get("thread-3-write-24") == "value",
                "concurrent writes did not persist across reopen");
    }
}

} // namespace

int main() {
    try {
        test_insert_update_and_missing();
        test_delete();
        test_empty_and_binary_data();
        test_corruption_is_rejected();
        test_interrupted_header_recovery();
        test_database_size_limit();
        test_thread_serialized_access();
    } catch (const std::exception& error) {
        std::cerr << "Test failure: " << error.what() << '\n';
        return 1;
    }
    std::cout << "All key-value store tests passed\n";
    return 0;
}
