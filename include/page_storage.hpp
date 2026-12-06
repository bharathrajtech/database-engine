#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>

namespace mini_kv {

// Page identifiers are logical IDs; ID zero is reserved for the database header.
using PageId = std::uint64_t;
inline constexpr std::size_t kPageSize = 4096;

// A data page is a fixed-size buffer of raw bytes.
struct Page {
    std::array<std::byte, kPageSize> bytes{};
};

// Owns a page database file and serializes calls made through this instance.
class PageStorage {
public:
    // Opens a database, creates its header if new, and validates it if it exists.
    explicit PageStorage(const std::filesystem::path& path);
    // Closes the database file descriptor; call sync() for explicit durability.
    ~PageStorage();

    // Copying is disabled because this object owns a file descriptor and mutex.
    PageStorage(const PageStorage&) = delete;
    PageStorage& operator=(const PageStorage&) = delete;
    PageStorage(PageStorage&&) = delete;
    PageStorage& operator=(PageStorage&&) = delete;

    // Appends a zero-filled page and returns its sequential ID.
    [[nodiscard]] PageId allocate_page();
    // Reads a complete allocated page; page ID zero is reserved.
    [[nodiscard]] Page read_page(PageId page_id) const;
    // Writes a complete allocated page to the file/page cache.
    void write_page(PageId page_id, const Page& page);
    // Returns the number of allocated data pages, excluding the header page.
    [[nodiscard]] PageId page_count() const;
    // Synchronizes pending file changes with fsync().
    void sync();

private:
    // Checks that an ID refers to an allocated data page.
    void validate_page_id(PageId page_id) const;
    // Reads the page count without locking; callers must already hold mutex_.
    [[nodiscard]] PageId page_count_unlocked() const;

    int fd_ = -1;
    mutable std::mutex mutex_;
};

} // namespace mini_kv
