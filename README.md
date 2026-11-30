# Minimal Persistent Key-Value Store

A small Linux/C++20 key-value database with a command-line interface. It stores arbitrary byte strings, persists each successful mutation, and rebuilds its in-memory index by replaying the database file at startup.

## Architecture

- `include/kv_store.hpp` exposes `mini_kv::Store`.
- `src/kv_store.cpp` implements the append-only file, replay, checksums, and map-backed index.
- `src/main.cpp` provides a line-oriented terminal interface.
- `tests/` contains API/unit tests and a separate-process persistence test.

There is one in-memory `std::unordered_map<std::string, std::string>` index. Startup scans the file from beginning to end; a `PUT` replaces the current map value and a `DELETE` removes it. No tree, cache layer, transaction manager, or recovery log is used.

## On-disk format

All integers are unsigned and little-endian.

1. Eight-byte file header: ASCII bytes `MINIKV1` followed by newline.
2. Zero or more records:
   - 1-byte operation (`1` = PUT, `2` = DELETE)
   - 4-byte key length
   - 4-byte value length
   - key bytes, then value bytes
   - 4-byte FNV-1a checksum

The checksum covers the operation, both length fields, key, and value (not the checksum itself). DELETE records have a zero-length value. The length fields permit keys and values up to `2^32-1` bytes individually. Empty keys and values are valid.

### Missing and corrupted files

A missing file is created with the versioned header. An empty existing file is initialized the same way. On open, a bad header/version, unknown operation, invalid DELETE record, truncated record, or checksum mismatch raises an error and the CLI exits nonzero; the file is not silently reset or repaired. FNV-1a detects accidental corruption but is not cryptographic and does not protect against deliberate modification.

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

### Per-record checksum and strict recovery

- **Problem solved:** Detect incomplete or damaged records instead of returning silently incorrect values.
- **Alternatives:** Trust file contents, or silently truncate an invalid tail and continue.
- **Choice:** Validate every record and fail opening on any detected corruption. This deterministic policy avoids making an irreversible repair decision.
- **Limitations:** A torn final write makes the whole database unavailable until an operator restores or repairs it; FNV-1a is not a security primitive.
- **Production direction:** Use a stronger integrity scheme, explicit recovery tooling, backups, and a documented repair policy.

### Synchronous append and `fsync`

- **Problem solved:** Ensure a successful mutation is written to the file before the in-memory map reports it as complete.
- **Alternatives:** Buffered stream writes, periodic sync, or asynchronous group commit.
- **Choice:** Append via Linux file-descriptor I/O and `fsync` after each record.
- **Limitations:** Each mutation incurs a sync cost. A failed/short write or sync can leave an incomplete tail, which strict startup validation rejects. This is not a guarantee against every device or filesystem failure.
- **Production direction:** Define the required durability contract, handle directory metadata durability where needed, and consider group commit after measuring throughput.

### Simple exclusive-access model

- **Problem solved:** Keep the implementation focused and prevent introducing locking/recovery complexity prematurely.
- **Choice:** The API is intended for a single process and one writer; it does not coordinate concurrent opens or mutations.
- **Limitations:** Concurrent processes can interleave operations or hold stale in-memory indexes, so concurrent use is unsupported.
- **Production direction:** Add process-level locking and an explicit concurrency/transaction model.

## Known limitations

- No compaction: historical versions and deleted keys remain in the file.
- Startup performs a full sequential scan; the current map must fit in memory.
- One process should access a database at a time; there is no locking or concurrent-writer protocol.
- No multi-operation transactions, snapshots, WAL, replication, or crash-tail repair.
- FNV-1a detects many accidental changes but is not cryptographically secure.
- CLI input is whitespace-delimited hexadecimal rather than a binary-safe interactive terminal protocol.
