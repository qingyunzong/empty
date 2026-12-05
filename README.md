# SSTable Prefix-Compressed Block and Two-Level Index

A dependency-free, embeddable C++17 implementation of the core
BlockBasedTable encoding used by LevelDB/RocksDB-style ordered key-value
stores. The library provides prefix-compressed data/index blocks, restart
points with bidirectional iteration, shortest separator/successor keys,
configurable partitioned index blocks, a top-level index, a fixed footer, and
CRC32C tamper detection.

The project builds with:

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

All library and test targets compile with
`-Wall -Wextra -Wconversion -Werror`.

## Public API

- `include/sstable/block.h`: `BlockBuilder`, `Block`, and `BlockIterator`.
- `include/sstable/separator.h`: `FindShortestSeparator` and
  `FindShortSuccessor`.
- `include/sstable/table.h`: `TableOptions`, `TableBuilder`, `TableReader`,
  and `TableIterator`.
- `include/sstable/footer.h`: fixed footer and `BlockHandle` encoding.
- `include/sstable/byte_utils.h`: Varint32, little-endian fixed integers, and
  software CRC32C.
- `include/sstable/status.h`: `Status` and `Result<T>`.

## Block encoding

Every record is encoded as the LevelDB-compatible Varint triple:

```text
shared_bytes(varint32)
unshared_bytes(varint32)
value_length(varint32)
key_delta(unshared_bytes)
value(value_length)
```

At every restart point (default every 16 records, configurable),
`shared_bytes` is zero and the complete key is stored. The block trailer is:

```text
restart_offset[0] : uint32 LE
...
restart_offset[num_restarts - 1] : uint32 LE
num_restarts : uint32 LE
```

`BlockIterator::Seek` binary-searches restart keys, then decodes the selected
restart segment linearly. `SeekForPrev` selects the last restart key not
greater than the target and scans forward to the largest matching record.
`Prev` handles both within-segment movement and exact crossing to the final
record of the previous restart segment.

Keys are compared as unsigned byte strings, so keys containing `0x00` and
other binary bytes are supported.

## Separator optimization

For adjacent data blocks with last key `a` and first key `b`,
`FindShortestSeparator(a, b)` returns a shortest byte string `s` satisfying:

```text
a <= s < b
```

The implementation considers truncated increment-prefix candidates and the
special boundary where the direct increment equals the next block's first
key. `FindShortSuccessor` returns the shortest strict successor; an
all-`0xff` key is extended with `0x00`.

## Two-level partitioned table

`TableBuilder` writes:

1. Prefix-compressed data blocks, each followed by `uint32 LE CRC32C`.
2. One index entry per data block: shortest separator -> encoded
   `BlockHandle(offset, size, crc32c)`.
3. Index entries are grouped into sub-index blocks according to
   `TableOptions::index_block_size`. Each sub-index block is itself a
   prefix-compressed restart block and has a CRC32C frame.
4. A top-level prefix-compressed index contains one entry per index
   partition. Its key is the shortest separator between the last data key
   covered by partition `p` and the first data key covered by partition
   `p + 1`; the final key is a shortest successor. Its value is the
   partition `BlockHandle`.
5. A fixed 128-byte `Footer` contains the `SSTBLK2\0` magic, format version,
   top-index handle and CRC, block/partition/key counts, and a CRC32C over
   the covered footer fields.

`TableReader::Open` verifies the footer and top-index CRC. Index partitions
and data blocks are loaded lazily and cached through shared blocks.
`TableIterator` supports `Seek`, `SeekForPrev`, `Next`, `Prev`,
`SeekToFirst`, and `SeekToLast` across data-block, index-partition, and
top-index boundaries. CRC or structural failures are returned as
`StatusCode::Corruption` and exposed through iterator `status()`.

## Usage example

```cpp
#include "sstable/table.h"

#include <iostream>

using namespace sstable;

int main() {
  TableOptions options;
  options.restart_interval = 16;
  options.data_block_size = 4096;
  options.index_block_size = 1024;

  TableBuilder builder(options);
  if (!builder.Add("user:1", "Alice").ok()) return 1;
  if (!builder.Add("user:2", "Bob").ok()) return 1;

  Result<std::string> built = builder.Finish();
  if (!built.ok()) return 1;
  std::string file_bytes = built.Take();

  Result<TableReader> opened = TableReader::Open(std::move(file_bytes));
  if (!opened.ok()) return 1;
  TableReader reader = opened.Take();

  TableIterator it = reader.NewIterator();
  it.Seek("user:2");
  if (it.Valid() && it.key() == "user:2") {
    std::cout << std::string(it.value()) << '\n';
  }

  for (it.SeekToFirst(); it.Valid(); it.Next()) {
    std::cout << std::string(it.key()) << " = "
              << std::string(it.value()) << '\n';
  }
  return it.status().ok() ? 0 : 1;
}
```

Direct block usage follows the same builder/parse/iterator pattern in
`tests/sstable_tests.cpp`.

## Test coverage

The self-contained test executable covers:

- Exact Varint triple and restart-array byte layout.
- Tens of thousands of long common-prefix keys containing embedded `0x00` and
  high bytes.
- Forward/reverse traversal and exact/random `Seek`/`SeekForPrev` results
  against `std::lower_bound`/`std::upper_bound`.
- `Prev` across restart segments and data/index/top partition boundaries.
- Separator invariants and brute-force shortest-length checks over small byte
  alphabets.
- Multi-partition table lookup, full forward/reverse scans, point `Get`, and
  randomized target checks.
- Single-byte mutations in data, index partition, top index, CRC trailer,
  footer checksummed bytes, and magic, all intercepted as corruption.
- CRC32C known vectors and an empty-key table.

The test binary also runs cleanly under AddressSanitizer and UndefinedBehavior
Sanitizer when LeakSanitizer is unavailable in the execution environment.
