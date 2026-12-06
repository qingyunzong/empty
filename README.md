嵌入式事务键值引擎（RocksDB `WriteBatchWithIndex` 架构）允许长事务在真正提交写入底层存储前，把成千上万条 `Put`、`Delete`、`SingleDelete` 与 `Merge` 操作缓存进内存写批（WriteBatch），同时要求事务内的点查与双向范围扫描能够实时看到“底层快照 + 本事务尚未提交的修改”（Read-Your-Own-Writes），并支持嵌套保存点（SavePoint）局部回滚。请为键值事务存储实现一套可嵌入的 C++17 `WriteBatchWithIndex` 事务写批索引与增量合并迭代器核心库（零外部依赖，`-Wall -Wextra -Wconversion -Werror`）。实现要点：1）有序写批缓冲区与内存跳过表/平衡树索引：支持 `overwrite_key = true`（仅保留同键最新操作）与 `overwrite_key = false`（按批内序号保留同键全部操作以支持连续 `Merge` 增量叠加）两种模式；精确支持 `SetSavePoint()`、`RollbackToSavePoint()` 与 `PopSavePoint()` 多层嵌套回滚（回滚时必须把写批字节缓冲与索引同时精确还原至保存点前的历史键版本，不能留下幽灵键或丢失保存点前已写的同键旧值）；2）`GetFromBatchAndDB` 与 `NewIteratorWithBase` 双向合并迭代器：将底层有序基线快照迭代器与写批索引迭代器实时归并，支持 `Seek`、`SeekForPrev`、`Next`、`Prev`；当写批中对某键存在 `Delete` 墓碑时彻底屏蔽底层对应键，存在多条 `Merge`（如计数器累加/列表追加）时按序折叠至底层基线值或批内前置 `Put` 上；3）正确处理跨连续墓碑的反向 `Prev()` 与正向 `Next()` 跳过逻辑，确保在写批删除了基线中大段连续键时迭代器绝不返回已删键或陷入死循环。测试须覆盖多层嵌套 SavePoint 回滚同键多版本、`Put`/`Merge`/`Delete` 交错叠加与全方向 `Seek/SeekForPrev/Next/Prev` 遍历与参考有序映射 100% 一致。

## wbwi — embeddable transactional write-batch index

Zero-dependency C++17 implementation of the RocksDB
`WriteBatchWithIndex` architecture. All code lives under namespace `wbwi`.

### Layout

- `include/wbwi/write_batch_with_index.h` — public API.
- `src/write_batch_with_index.cpp` — serialized byte buffer, ordered index,
  save-point log, merge folding and the bidirectional merging iterator.
- `tests/` — deterministic cases plus randomized differential testing
  against an independent reference model.

### Core pieces

- **Serialized write batch.** Every `Put` / `Delete` / `SingleDelete` /
  `Merge` record is appended to a length-prefixed byte buffer
  (`tag | varint32 key-len | key | varint32 value-len | value`).
- **Ordered in-memory index.** A red-black tree (`std::map` with a
  transparent comparator) maps each key to its full per-key record history,
  each entry remembering the byte offset/length inside the buffer.
  - `overwrite_key = false` keeps every operation in batch order so chains of
    consecutive `Merge` operands stack.
  - `overwrite_key = true` discards the buffered history on a fresh `Put` /
    delete; trailing merges still fold in order.
- **Nested save points.** Each save point records the byte-buffer size and,
  for every key first touched while active, a snapshot of its prior index
  entries. `RollbackToSavePoint()` truncates the buffer and restores every
  touched key exactly (erasing keys that did not exist before the point, so
  no ghost keys remain). `PopSavePoint()` merges the inner log into the
  still-active outer point.
- **Merge folding.** `BuildEffect` is a small state machine that folds
  contiguous `Merge` operands onto a preceding `Put` value; trailing operands
  with no in-batch base are reported as `MergeOnly` and folded onto the
  baseline by `GetFromBatchAndDB` / the merging iterator. A tombstone marks
  the baseline as masked, so later merges fold on an empty base.
- **Merging iterator.** `NewIteratorWithBase` owns a baseline iterator and
  merge-joins it with the batch index in both directions. Every loop
  iteration advances at least one cursor, which makes long runs of
  consecutive tombstones terminate instead of spinning; shared keys always
  resolve in favor of the batch.

### Built-in merge operators

- `wbwi::StringAppendOperator()` — list-append concatenation.
- `wbwi::UInt64AddOperator()` — decimal unsigned counter addition with
  overflow and parse validation.

Custom operators implement `wbwi::MergeOperator::FullMergeV2`.

### Build and test

```sh
cmake -S . -B build
cmake --build build -j
ctest --test-dir build --output-on-failure
```

The library and tests compile cleanly with
`-Wall -Wextra -Wconversion -Werror` (also verified under
`-Wpedantic -Wshadow` and AddressSanitizer/UndefinedBehaviorSanitizer).

### Minimal usage

```cpp
#include "wbwi/write_batch_with_index.h"
using namespace wbwi;

WriteBatchWithIndex batch(UInt64AddOperator());
batch.Merge("counter", "5");
batch.SetSavePoint();
batch.Delete("counter");
batch.RollbackToSavePoint();          // merge operand is visible again

std::string value;
auto s = batch.GetFromBatchAndDB(db, "counter", &value);
auto it = batch.NewIteratorWithBase(db.NewIterator());
for (it->SeekToFirst(); it->Valid(); it->Next()) { /* ... */ }
```
