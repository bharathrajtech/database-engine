#include "page_storage.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <limits>
#include <stdexcept>
#include <string>
#include <system_error>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace mini_kv {
using namespace std;

namespace {

constexpr array<unsigned char, 8> kMagic{
    'M', 'I', 'N', 'I', 'P', 'A', 'G', 'E'};
constexpr uint32_t kFormatVersion = 1;
constexpr size_t kVersionOffset = 8;
constexpr size_t kPageSizeOffset = 12;
constexpr size_t kChecksumOffset = 16;
constexpr size_t kMetadataSize = kChecksumOffset + sizeof(uint32_t);
constexpr off_t kPageSizeAsOffset = static_cast<off_t>(kPageSize);

// Converts the current POSIX errno value into a descriptive C++ system error.
[[noreturn]] void throw_system_error(const string& action) {
    const int error_code = errno;
    throw system_error(error_code, generic_category(), action);
}

// Writes all requested bytes at an explicit file offset, retrying interruptions.
void write_all_at(int fd, const unsigned char* data, size_t size,
                  off_t offset, const string& action) {
    size_t written = 0;
    while (written < size) {
        const auto result = ::pwrite(
            fd, data + written, size - written,
            offset + static_cast<off_t>(written));
        if (result < 0) {
            if (errno == EINTR) {
                continue;
            }
            throw_system_error(action);
        }
        if (result == 0) {
            throw runtime_error(action + ": write made no progress");
        }
        written += static_cast<size_t>(result);
    }
}

// Reads all requested bytes at an explicit offset, retrying interruptions.
void read_all_at(int fd, unsigned char* data, size_t size,
                 off_t offset, const string& action) {
    size_t read_count = 0;
    while (read_count < size) {
        const auto result = ::pread(
            fd, data + read_count, size - read_count,
            offset + static_cast<off_t>(read_count));
        if (result < 0) {
            if (errno == EINTR) {
                continue;
            }
            throw_system_error(action);
        }
        if (result == 0) {
            throw runtime_error(action + ": unexpected end of file");
        }
        read_count += static_cast<size_t>(result);
    }
}

// Encodes a 32-bit integer into the file's little-endian byte order.
void store_u32_le(unsigned char* destination, uint32_t value) {
    for (unsigned int byte = 0; byte < sizeof(value); ++byte) {
        destination[byte] =
            static_cast<unsigned char>((value >> (byte * 8U)) & 0xffU);
    }
}

// Decodes a little-endian 32-bit integer from the file.
uint32_t load_u32_le(const unsigned char* source) {
    uint32_t value = 0;
    for (unsigned int byte = 0; byte < sizeof(value); ++byte) {
        value |= static_cast<uint32_t>(source[byte]) << (byte * 8U);
    }
    return value;
}

// Computes the FNV-1a checksum used to detect accidental header corruption.
uint32_t checksum(const unsigned char* data, size_t size) {
    uint32_t hash = 2166136261U;
    for (size_t i = 0; i < size; ++i) {
        hash ^= data[i];
        hash *= 16777619U;
    }
    return hash;
}

// Builds a zero-filled header page with the format metadata and checksum.
array<unsigned char, kPageSize> make_header_page() {
    array<unsigned char, kPageSize> header{};
    copy(kMagic.begin(), kMagic.end(), header.begin());
    store_u32_le(header.data() + kVersionOffset, kFormatVersion);
    store_u32_le(header.data() + kPageSizeOffset,
                 static_cast<uint32_t>(kPageSize));
    store_u32_le(header.data() + kChecksumOffset,
                 checksum(header.data(), kChecksumOffset));
    return header;
}

// Rejects headers with an unknown format or any invalid metadata/padding.
void validate_header_page(const array<unsigned char, kPageSize>& header) {
    if (!equal(kMagic.begin(), kMagic.end(), header.begin())) {
        throw runtime_error("invalid database header: bad magic signature");
    }
    if (load_u32_le(header.data() + kVersionOffset) != kFormatVersion) {
        throw runtime_error("incompatible database format version");
    }
    if (load_u32_le(header.data() + kPageSizeOffset) != kPageSize) {
        throw runtime_error("incompatible database page size");
    }
    if (load_u32_le(header.data() + kChecksumOffset)
        != checksum(header.data(), kChecksumOffset)) {
        throw runtime_error("invalid database header: checksum mismatch");
    }
    if (!all_of(header.begin() + kMetadataSize, header.end(),
                [](unsigned char byte) { return byte == 0; })) {
        throw runtime_error("invalid database header: reserved bytes are nonzero");
    }
}

// Maps a logical page ID to its byte offset after checking file-offset bounds.
off_t page_offset(PageId page_id) {
    const auto maximum_offset =
        static_cast<uint64_t>(numeric_limits<off_t>::max());
    const auto maximum_page_id = maximum_offset / kPageSize - 1;
    if (page_id > maximum_page_id) {
        throw overflow_error("page ID cannot be represented as a file offset");
    }
    return static_cast<off_t>(page_id * kPageSize);
}

// Requests synchronization of file contents and metadata through fsync().
void sync_file(int fd, const string& action) {
    if (::fsync(fd) < 0) {
        throw_system_error(action);
    }
}

} // namespace

// Opens or creates a page file, initializes a new header, and validates existing files.
PageStorage::PageStorage(const filesystem::path& path) {
    fd_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd_ < 0) {
        throw_system_error("open page database " + path.string());
    }

    try {
        struct stat info {};
        if (::fstat(fd_, &info) < 0) {
            throw_system_error("stat page database");
        }
        if (!S_ISREG(info.st_mode)) {
            throw runtime_error("page database must be a regular file");
        }
        if (info.st_size == 0) {
            const auto header = make_header_page();
            write_all_at(fd_, header.data(), header.size(), 0,
                         "write database header");
            sync_file(fd_, "sync database header");
        } else {
            if (info.st_size < kPageSizeAsOffset) {
                throw runtime_error("truncated database header page");
            }
            if (info.st_size % kPageSizeAsOffset != 0) {
                throw runtime_error("database file has a truncated page");
            }

            array<unsigned char, kPageSize> header{};
            read_all_at(fd_, header.data(), header.size(), 0,
                        "read database header");
            validate_header_page(header);
        }
    } catch (...) {
        ::close(fd_);
        fd_ = -1;
        throw;
    }
}

// Closes the owned file descriptor when the manager leaves scope.
PageStorage::~PageStorage() {
    if (fd_ >= 0) {
        ::close(fd_);
    }
}

// Returns the number of data pages based on the validated file length.
PageId PageStorage::page_count_unlocked() const {
    struct stat info {};
    if (::fstat(fd_, &info) < 0) {
        throw_system_error("stat page database");
    }
    if (info.st_size < kPageSizeAsOffset
        || info.st_size % kPageSizeAsOffset != 0) {
        throw runtime_error("page database has an invalid file size");
    }
    return static_cast<PageId>(info.st_size / kPageSizeAsOffset) - 1;
}

// Ensures a page ID refers to an allocated data page, not the header or file tail.
void PageStorage::validate_page_id(PageId page_id) const {
    if (page_id == 0 || page_id > page_count_unlocked()) {
        throw out_of_range("invalid data page ID");
    }
}

// Appends one zero-initialized page and returns its sequential page ID.
PageId PageStorage::allocate_page() {
    const lock_guard<mutex> lock(mutex_);
    struct stat info {};
    if (::fstat(fd_, &info) < 0) {
        throw_system_error("stat page database before allocation");
    }
    if (info.st_size < kPageSizeAsOffset
        || info.st_size % kPageSizeAsOffset != 0) {
        throw runtime_error("page database has an invalid file size");
    }

    const auto current_count =
        static_cast<PageId>(info.st_size / kPageSizeAsOffset) - 1;
    if (current_count == numeric_limits<PageId>::max()) {
        throw overflow_error("page ID space is exhausted");
    }
    const PageId new_page_id = current_count + 1;
    const off_t offset = page_offset(new_page_id);

    const Page empty_page{};
    try {
        write_all_at(fd_,
                     reinterpret_cast<const unsigned char*>(empty_page.bytes.data()),
                     empty_page.bytes.size(), offset, "allocate zeroed page");
    } catch (...) {
        const auto write_failure = current_exception();
        if (::ftruncate(fd_, info.st_size) < 0) {
            throw runtime_error(
                "page allocation failed and partial page could not be truncated");
        }
        try {
            sync_file(fd_, "sync page allocation rollback");
        } catch (const exception& rollback_error) {
            throw runtime_error(
                string("page allocation failed and rollback sync failed: ")
                + rollback_error.what());
        }
        rethrow_exception(write_failure);
    }
    return new_page_id;
}

// Reads one complete allocated data page into a caller-owned Page value.
Page PageStorage::read_page(PageId page_id) const {
    const lock_guard<mutex> lock(mutex_);
    validate_page_id(page_id);

    Page page{};
    read_all_at(fd_, reinterpret_cast<unsigned char*>(page.bytes.data()),
                page.bytes.size(), page_offset(page_id), "read data page");
    return page;
}

// Replaces one allocated data page; durability requires a later sync() call.
void PageStorage::write_page(PageId page_id, const Page& page) {
    const lock_guard<mutex> lock(mutex_);
    validate_page_id(page_id);

    write_all_at(fd_,
                 reinterpret_cast<const unsigned char*>(page.bytes.data()),
                 page.bytes.size(), page_offset(page_id), "write data page");
}

// Returns the allocated data-page count, excluding reserved page zero.
PageId PageStorage::page_count() const {
    const lock_guard<mutex> lock(mutex_);
    return page_count_unlocked();
}

// Flushes pending page-file modifications through fsync().
void PageStorage::sync() {
    const lock_guard<mutex> lock(mutex_);
    sync_file(fd_, "sync page database");
}

} // namespace mini_kv
