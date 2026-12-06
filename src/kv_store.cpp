#include "kv_store.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <exception>
#include <stdexcept>
#include <system_error>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace mini_kv {
using namespace std;

namespace {

// These bytes identify the file format; changing the format should use a new version.
constexpr array<unsigned char, 8> kFileHeader{
    'M', 'I', 'N', 'I', 'K', 'V', '1', '\n'};
// Each record starts with an operation byte and two 32-bit lengths.
constexpr uint8_t kPut = 1;
constexpr uint8_t kDelete = 2;
constexpr size_t kRecordPrefixSize = 9;
constexpr size_t kChecksumSize = 4;
constexpr uint64_t kMaxDatabaseSize = 32ULL * 1024ULL * 1024ULL;

[[noreturn]] void throw_system_error(const string& action) {
    const int error_code = errno;
    throw system_error(error_code, generic_category(), action);
}

void write_all(int fd, const unsigned char* data, size_t size) {
    size_t written = 0;
    while (written < size) {
        // write() may finish only part of the request, so continue until all bytes are written.
        const auto result = ::write(fd, data + written, size - written);
        if (result < 0) {
            if (errno == EINTR) {
                // A signal interrupted the call before it could finish; retry the remaining bytes.
                continue;
            }
            throw_system_error("write database");
        }
        if (result == 0) {
            throw runtime_error("write database: no progress");
        }
        written += static_cast<size_t>(result);
    }
}

void read_exact_at(int fd, unsigned char* data, size_t size, off_t offset,
                   const string& context) {
    size_t read_count = 0;
    while (read_count < size) {
        // pread() reads at an explicit offset, so parsing does not depend on a shared file cursor.
        const auto result = ::pread(fd, data + read_count, size - read_count,
                                    offset + static_cast<off_t>(read_count));
        if (result < 0) {
            if (errno == EINTR) {
                continue;
            }
            throw_system_error("read database");
        }
        if (result == 0) {
            throw runtime_error("corrupt database: truncated " + context);
        }
        read_count += static_cast<size_t>(result);
    }
}

void truncate_and_sync(int fd, off_t offset, const string& context) {
    if (::ftruncate(fd, offset) < 0) {
        throw_system_error("truncate database during " + context);
    }
    if (::fsync(fd) < 0) {
        throw_system_error("sync database during " + context);
    }
}

void write_and_sync(int fd, const unsigned char* data, size_t size,
                    off_t starting_offset, const string& context) {
    try {
        write_all(fd, data, size);
        if (::fsync(fd) < 0) {
            throw_system_error("sync database " + context);
        }
    } catch (...) {
        const auto write_failure = current_exception();
        try {
            // Restore the file to its pre-write length if this process is still alive.
            truncate_and_sync(fd, starting_offset, "rollback after " + context);
        } catch (const exception& rollback_failure) {
            throw runtime_error(context + " failed and rollback also failed: "
                                + rollback_failure.what());
        }
        rethrow_exception(write_failure);
    }
}

void append_u32(vector<unsigned char>& output, uint32_t value) {
    // Store least-significant byte first so the file uses a defined little-endian format.
    for (unsigned int shift = 0; shift < 32; shift += 8) {
        output.push_back(static_cast<unsigned char>((value >> shift) & 0xffU));
    }
}

uint32_t decode_u32(const unsigned char* input) {
    // Reconstruct the same little-endian 32-bit integer written by append_u32().
    return static_cast<uint32_t>(input[0])
        | (static_cast<uint32_t>(input[1]) << 8U)
        | (static_cast<uint32_t>(input[2]) << 16U)
        | (static_cast<uint32_t>(input[3]) << 24U);
}

uint32_t checksum(const unsigned char* data, size_t size) {
    // FNV-1a is a small accidental-corruption check, not a cryptographic hash.
    uint32_t hash = 2166136261U;
    for (size_t i = 0; i < size; ++i) {
        hash ^= data[i];
        hash *= 16777619U;
    }
    return hash;
}

void apply_record(unordered_map<string, string>& values,
                  uint8_t operation, string key, string value) {
    // Replaying records in order makes the latest PUT or DELETE determine current state.
    if (operation == kPut) {
        values[move(key)] = move(value);
    } else {
        values.erase(key);
    }
}

} // namespace

Store::Store(const filesystem::path& path) : path_(path) {
    // O_APPEND directs each mutation to the file end; O_CREAT initializes missing databases.
    fd_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd_ < 0) {
        throw_system_error("open database " + path.string());
    }

    try {
        struct stat info {};
        if (::fstat(fd_, &info) < 0) {
            throw_system_error("stat database");
        }
        if (static_cast<uint64_t>(info.st_size) > kMaxDatabaseSize) {
            throw length_error("database exceeds the 32 MiB size limit");
        }
        if (info.st_size == 0) {
            write_and_sync(fd_, kFileHeader.data(), kFileHeader.size(), 0,
                           "database header");
        } else if (info.st_size < static_cast<off_t>(kFileHeader.size())) {
            // A matching header prefix can only be an interrupted initialization.
            array<unsigned char, kFileHeader.size()> partial_header{};
            read_exact_at(fd_, partial_header.data(),
                          static_cast<size_t>(info.st_size), 0, "partial file header");
            if (!equal(partial_header.begin(),
                       partial_header.begin() + info.st_size,
                       kFileHeader.begin())) {
                throw runtime_error("corrupt database: invalid partial file header");
            }
            truncate_and_sync(fd_, 0, "recover interrupted header");
            write_and_sync(fd_, kFileHeader.data(), kFileHeader.size(), 0,
                           "database header");
        }
        load();
    } catch (...) {
        // Construction failed, so release the descriptor before propagating the error.
        ::close(fd_);
        fd_ = -1;
        throw;
    }
}

Store::~Store() {
    if (fd_ >= 0) {
        ::close(fd_);
    }
}

void Store::load() {
    struct stat info {};
    if (::fstat(fd_, &info) < 0) {
        throw_system_error("stat database");
    }
    if (static_cast<uint64_t>(info.st_size) > kMaxDatabaseSize) {
        throw length_error("database exceeds the 32 MiB size limit");
    }
    if (info.st_size < static_cast<off_t>(kFileHeader.size())) {
        throw runtime_error("corrupt database: truncated file header");
    }

    array<unsigned char, kFileHeader.size()> header{};
    read_exact_at(fd_, header.data(), header.size(), 0, "file header");
    if (header != kFileHeader) {
        throw runtime_error("corrupt database: invalid file header or version");
    }

    off_t offset = static_cast<off_t>(kFileHeader.size());
    while (offset < info.st_size) {
        if (info.st_size - offset < static_cast<off_t>(kRecordPrefixSize + kChecksumSize)) {
            truncate_and_sync(fd_, offset, "recover incomplete final record");
            break;
        }

        array<unsigned char, kRecordPrefixSize> prefix{};
        read_exact_at(fd_, prefix.data(), prefix.size(), offset, "record header");
        const auto operation = prefix[0];
        const auto key_size = decode_u32(prefix.data() + 1);
        const auto value_size = decode_u32(prefix.data() + 5);
        if (operation != kPut && operation != kDelete) {
            throw runtime_error("corrupt database: invalid record operation");
        }
        if (operation == kDelete && value_size != 0) {
            throw runtime_error("corrupt database: invalid delete record");
        }

        // Use a wider type for addition so hostile/corrupt lengths cannot wrap at 32 bits.
        const auto content_size = static_cast<uint64_t>(key_size) + value_size;
        const auto total_size = static_cast<uint64_t>(kRecordPrefixSize)
            + content_size + kChecksumSize;
        if (total_size > static_cast<uint64_t>(info.st_size - offset)) {
            truncate_and_sync(fd_, offset, "recover incomplete final record");
            break;
        }

        vector<unsigned char> content(static_cast<size_t>(content_size));
        if (!content.empty()) {
            read_exact_at(fd_, content.data(), content.size(),
                          offset + static_cast<off_t>(kRecordPrefixSize),
                          "record data");
        }

        array<unsigned char, kChecksumSize> stored_checksum{};
        const auto checksum_offset = offset + static_cast<off_t>(kRecordPrefixSize)
            + static_cast<off_t>(content_size);
        read_exact_at(fd_, stored_checksum.data(), stored_checksum.size(),
                      checksum_offset, "record checksum");

        vector<unsigned char> checksum_input;
        checksum_input.reserve(kRecordPrefixSize + content.size());
        checksum_input.insert(checksum_input.end(), prefix.begin(), prefix.end());
        checksum_input.insert(checksum_input.end(), content.begin(), content.end());
        // Validate the complete record before applying it to the in-memory index.
        if (decode_u32(stored_checksum.data())
            != checksum(checksum_input.data(), checksum_input.size())) {
            throw runtime_error("corrupt database: record checksum mismatch");
        }

        string key;
        string value;
        // Explicit lengths preserve embedded NULs and other arbitrary byte values.
        if (key_size != 0) {
            key.assign(reinterpret_cast<const char*>(content.data()), key_size);
        }
        if (value_size != 0) {
            value.assign(
                reinterpret_cast<const char*>(content.data() + key_size), value_size);
        }
        apply_record(values_, operation, move(key), move(value));
        offset += static_cast<off_t>(total_size);
    }
}

void Store::append_record(uint8_t operation, const string& key,
                          const string& value) {
    if (key.size() > UINT32_MAX || value.size() > UINT32_MAX) {
        throw length_error("key or value exceeds the 32-bit storage limit");
    }

    struct stat info {};
    if (::fstat(fd_, &info) < 0) {
        throw_system_error("stat database before append");
    }
    if (static_cast<uint64_t>(info.st_size) > kMaxDatabaseSize) {
        throw length_error("database exceeds the 32 MiB size limit");
    }
    const uint64_t record_size = kRecordPrefixSize + kChecksumSize
        + static_cast<uint64_t>(key.size()) + value.size();
    if (record_size > kMaxDatabaseSize - static_cast<uint64_t>(info.st_size)) {
        throw length_error("write would exceed the 32 MiB database size limit");
    }

    vector<unsigned char> record;
    record.reserve(kRecordPrefixSize + key.size() + value.size() + kChecksumSize);
    record.push_back(operation);
    append_u32(record, static_cast<uint32_t>(key.size()));
    append_u32(record, static_cast<uint32_t>(value.size()));
    record.insert(record.end(), key.begin(), key.end());
    record.insert(record.end(), value.begin(), value.end());
    // The checksum covers operation, lengths, and payload, but not its own stored bytes.
    append_u32(record, checksum(record.data(), record.size()));

    // Do not report success until synced; on failure, try to restore the prior file length.
    write_and_sync(fd_, record.data(), record.size(), info.st_size, "database record");
}

void Store::put(const string& key, const string& value) {
    lock_guard<mutex> lock(mutex_);
    const auto existing = values_.find(key);
    if (existing != values_.end()) {
        // Prepare the replacement before writing; swap is non-throwing after persistence succeeds.
        string replacement(value);
        append_record(kPut, key, value);
        existing->second.swap(replacement);
        return;
    }

    // Insert first so allocation errors happen before disk changes; undo it if persistence fails.
    const auto [inserted_at, inserted] = values_.try_emplace(key, value);
    try {
        append_record(kPut, key, value);
    } catch (...) {
        if (inserted) {
            values_.erase(inserted_at);
        }
        throw;
    }
}

optional<string> Store::get(const string& key) const {
    lock_guard<mutex> lock(mutex_);
    const auto found = values_.find(key);
    if (found == values_.end()) {
        return nullopt;
    }
    return found->second;
}

bool Store::erase(const string& key) {
    lock_guard<mutex> lock(mutex_);
    if (!values_.contains(key)) {
        // A missing delete is a no-op, so it need not grow the append-only file.
        return false;
    }
    append_record(kDelete, key, {});
    values_.erase(key);
    return true;
}

} // namespace mini_kv
