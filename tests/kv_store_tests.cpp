#include "kv_store.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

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
    {
        mini_kv::Store store(truncated.path());
        store.put("key", "value");
    }
    std::filesystem::resize_file(truncated.path(), 10);
    rejected = false;
    try {
        mini_kv::Store store(truncated.path());
    } catch (const std::runtime_error& error) {
        rejected = std::string(error.what()).find("corrupt database")
            != std::string::npos;
    }
    require(rejected, "truncated database was not rejected deterministically");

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

} // namespace

int main() {
    try {
        test_insert_update_and_missing();
        test_delete();
        test_empty_and_binary_data();
        test_corruption_is_rejected();
    } catch (const std::exception& error) {
        std::cerr << "Test failure: " << error.what() << '\n';
        return 1;
    }
    std::cout << "All key-value store tests passed\n";
    return 0;
}
