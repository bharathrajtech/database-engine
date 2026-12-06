# Minimal Persistent Key-Value Store

A small Linux/C++20 key-value database with a command-line interface. It stores arbitrary byte strings, persists each successful mutation, and rebuilds its in-memory index by replaying the database file at startup.

## Architecture

- `include/kv_store.hpp` exposes `mini_kv::Store`.
- `src/kv_store.cpp` implements the append-only file, replay, checksums, and map-backed index.
- `src/main.cpp` provides a line-oriented terminal interface.
- `tests/` contains API/unit tests and a separate-process persistence test.

There is one in-memory `std::unordered_map<std::string, std::string>` index. Startup scans the file from beginning to end; a `PUT` replaces the current map value and a `DELETE` removes it. One mutex serializes calls on a Store instance, including reads while a write is in progress. Multiple Store instances or processes opening the same file are not supported. No tree, cache layer, transaction manager, or separate recovery log is used.

## On-disk format

All integers are unsigned and little-endian.

1. Eight-byte file header: ASCII bytes `MINIKV1` followed by newline.
2. Zero or more records:
   - 1-byte operation (`1` = PUT, `2` = DELETE)
   - 4-byte key length
   - 4-byte value length
   - key bytes, then value bytes
   - 4-byte FNV-1a checksum

The checksum covers the operation, both length fields, key, and value (not the checksum itself). DELETE records have a zero-length value. The length fields permit keys and values up to `2^32-1` bytes individually, but the complete database file is limited to 32 MiB. Empty keys and values are valid.

### Missing and corrupted files

A missing file is created with the versioned header. An empty existing file is initialized the same way. A partial header that matches the beginning of the known header is treated as interrupted initialization and recreated. During replay, an incomplete final record is truncated back to its starting offset and synced; complete preceding records remain available. A bad header/version, unknown operation, invalid DELETE record, or checksum mismatch raises an error and the CLI exits nonzero. A database larger than 32 MiB is rejected before replay, and writes that would exceed the limit are rejected. FNV-1a detects accidental corruption but is not cryptographic and does not protect against deliberate modification.

## Build and run

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
./build/kvstore ./data.kv
```

Commands are read from standard input, one per line. Keys and values use hexadecimal, with `-` representing an empty byte string:

```text
PUT 6b6579 76616c7565
GET 6b6579
DELETE 6b6579
QUIT
```

GET prints `VALUE <hex>` or `NOT_FOUND`; PUT prints `OK`; DELETE prints `DELETED` or `NOT_FOUND`. Hex input is case-insensitive; output is lowercase. A malformed command reports an error on standard error and the CLI continues reading commands. End-of-file exits normally.

## C++ API

```cpp
#include "kv_store.hpp"

mini_kv::Store store("data.kv");
store.put(std::string("binary\0key", 10), std::string("value"));
auto result = store.get(std::string("binary\0key", 10));
bool removed = store.erase(std::string("binary\0key", 10));
```

`get` returns `std::nullopt` when the key is absent. `erase` returns `true` only when an existing key was removed; deleting an absent key returns `false` and does not append a record. Database and I/O errors throw standard exceptions.

## Design decisions and trade-offs

### Append-only log and replay

- **Problem solved:** Updates, deletes, and persistence need a simple authoritative representation.
- **Alternatives:** Rewrite the whole file per update, or introduce a page-oriented index/tree.
- **Choice:** Append each operation and replay it into a hash map. This is easy to inspect and keeps the first version focused on correctness.
- **Limitations:** The file grows indefinitely, startup cost is proportional to the complete history, and memory use is proportional to live data.
- **Production direction:** Add a separately designed compaction/checkpoint strategy and an indexed page format only after measuring these costs.

### Length-prefixed binary strings

- **Problem solved:** Delimiters and null termination cannot represent arbitrary bytes.
- **Alternatives:** Escaping textual data or storing fixed-size values.
- **Choice:** Explicit little-endian lengths followed by uninterpreted bytes; the API uses `std::string` with explicit lengths.
- **Limitations:** The format has a 32-bit per-field size ceiling and fixed byte order.
- **Production direction:** Specify format evolution, limits, and compatibility/version migration more formally.

### Per-record checksum and tail recovery

- **Problem solved:** Detect incomplete or damaged records instead of returning silently incorrect values.
- **Alternatives:** Trust file contents, or silently truncate an invalid tail and continue.
- **Choice:** Validate every complete record. If replay finds an incomplete final record, truncate it to its starting offset and sync the repaired file; checksum mismatches and invalid records still fail opening.
- **Limitations:** A valid complete record that was written but not acknowledged may be replayed after restart. A failed rollback or storage-device failure can still leave uncertain state; FNV-1a is not a security primitive.
- **Production direction:** Use explicit recovery tooling, backups, and a documented repair policy. Request IDs and deduplication can later address retries with uncertain outcomes.

### Synchronous append and `fsync`

- **Problem solved:** Ensure a successful mutation is written to the file before the in-memory map reports it as complete.
- **Alternatives:** Buffered stream writes, periodic sync, or asynchronous group commit.
- **Choice:** Append via Linux file-descriptor I/O and `fsync` after each record.
- **Limitations:** Each mutation incurs a sync cost. A failed write or sync triggers a best-effort truncate rollback, and startup removes an incomplete final record. This is not a guarantee against every device or filesystem failure.
- **Production direction:** Define the required durability contract, handle directory metadata durability where needed, and consider group commit after measuring throughput.

### Mutex-serialized Store access

- **Problem solved:** Prevent data races and keep each mutation's file append, sync, and map update in one serialized critical section.
- **Choice:** A mutex protects all operations on one Store instance. Calls from multiple threads can safely share that instance, but there is no dedicated background writer thread.
- **Limitations:** Reads wait while a write is syncing. Separate Store instances and processes have independent locks and are unsupported.
- **Production direction:** Add process-level locking or a single-owner writer queue if multi-instance/process concurrency becomes a requirement.

## Known limitations

- No compaction: historical versions and deleted keys remain in the file.
- Startup performs a full sequential scan; the current map must fit in memory. The file-size cap bounds file input, not map and allocator overhead.
- Only one Store instance/process may access a database at a time. Calls on one instance are mutex-serialized.
- No multi-operation transactions, snapshots, WAL, replication, or request-ID deduplication.
- The append-only file cannot reclaim space; at the 32 MiB limit, updates and deletes that need another record are rejected.
- FNV-1a detects many accidental changes but is not cryptographically secure.
- CLI input is whitespace-delimited hexadecimal rather than a binary-safe interactive terminal protocol.

## Task 02: Page Storage Manager

The page manager is an independent storage layer; it does not replace or call the key-value store.

```text
PageStorage API
   | allocate/read/write/sync (mutex-serialized per instance)
   v
+----------------------+----------------------+----------------------+
| Page 0: file header  | Page 1: data         | Page 2..N: data      |
| magic/version/size/  | exactly 4096 bytes   | exactly 4096 bytes   |
| checksum             |                      |                      |
+----------------------+----------------------+----------------------+
   | pwrite/pread by byte offset; fsync on explicit sync()
   v
Linux file and page cache
```

### Page file format

Every page is 4096 bytes. Page ID 0 is reserved for the header; IDs 1 onward are data pages. Header fields are little-endian:

| Byte offsets | Size | Meaning |
| --- | ---: | --- |
| 0–7 | 8 | ASCII magic `MINIPAGE` |
| 8–11 | 4 | Format version (`1`) |
| 12–15 | 4 | Page size (`4096`) |
| 16–19 | 4 | FNV-1a checksum of bytes 0–15 |
| 20–4095 | 4076 | Reserved, must be zero |

Data pages are fixed-size raw byte arrays with no additional layout imposed by this module. The file size must be an exact multiple of 4096 and include at least the header page. Existing files with a truncated page, invalid header, unsupported version/page size, checksum mismatch, or nonzero reserved bytes are rejected.

### API example

```cpp
#include "page_storage.hpp"

mini_kv::PageStorage pages("pages.db");
const mini_kv::PageId id = pages.allocate_page(); // new pages are zero-filled
mini_kv::Page page{};
page.bytes[0] = std::byte{0x2a};
pages.write_page(id, page);
pages.sync(); // request durable synchronization
const auto loaded = pages.read_page(id);
```

`page_count()` counts data pages only. Page ID 0 and IDs beyond the current allocation range are invalid for read/write. Allocation returns sequential IDs beginning at 1. Calls on one manager instance are serialized with a mutex; multiple manager instances or processes opening the same file are unsupported and can race.

### Try the page storage demo

The project has no interactive page-storage CLI. This test/demo executable writes one known page and a separate invocation reads it back. Use a fresh database filename because the write probe expects its first page ID to be 1:

```sh
cmake -S . -B build
cmake --build build
./build/page_storage_process_probe write ./pages-demo.db
./build/page_storage_process_probe read ./pages-demo.db
```

The read command exits successfully when the page allocation and contents persisted. To use arbitrary page contents in an application, write a C++ program using the API example above and link it with the `page_storage` CMake target.

### Page IDs, offsets, and operating-system I/O

A page ID is a logical identifier, not a physical disk address. The manager maps it to a byte offset using `page_id * 4096`; the kernel and filesystem decide where file contents live on storage. A database page is also not inherently an OS virtual-memory page: 4096 bytes is a common VM page size on Linux, but the concepts and mechanisms are separate. `pread` and `pwrite` transfer file bytes and do not require mapping the file into process memory.

`pwrite` may transfer fewer bytes than requested. The manager loops from the returned byte count until the entire page is transferred, retries `EINTR`, and treats zero progress as an error. A failure after a partial data-page write can leave that page partly modified; this module has no page checksum, shadow copy, WAL, or transactional rollback.

### Visibility, synchronization, and failure cases

- `write_page()` and `allocate_page()` write via `pwrite`; once accepted, changes are visible through the kernel's file/page cache. Allocation writes a zero-filled page and extends the file; the next open derives its page count from the file length.
- `sync()` calls `fsync()`, asking Linux to synchronize file data and required metadata. Successful `fsync()` is the explicit durability boundary provided by this API, subject to filesystem and device behavior. `close()` is not a substitute for `sync()`.
- A process crash during an in-place page write can leave old, new, or mixed page contents. Fixed-size writes are not promised atomic. The header is validated at open, and incomplete file tails are rejected rather than repaired.
- New-file creation syncs its header page, but does not sync the parent directory; a power failure can therefore affect persistence of the directory entry.
- If an I/O call fails, the API throws. A failed/partial in-place page write may already have modified bytes, so callers must not assume the previous page contents remain intact.

### Build and tests

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

The page tests cover header validation, sequential/zeroed allocation, page reads and writes, reopen persistence, invalid IDs, truncated/corrupt files, and concurrent calls on one instance. A separate-process test explicitly calls `sync()` before reopening and verifying data.

### Page manager limitations and next steps

- No buffer pool, page cache, page checksums, WAL, transaction manager, page reuse, or cross-process locking.
- In-place writes can tear on process/system failure; `fsync()` does not make an individual page update transactional.
- Page allocation is durable after `sync()`; without it, a sudden system failure may lose the new file length or page contents.
- Every call operates on a full 4096-byte page; there are no partial-page APIs.
- Production improvements would include process-level file locking, checksums per data page, WAL or shadow paging for recovery, directory syncing for newly created files, and benchmarks before adding a buffer pool.
