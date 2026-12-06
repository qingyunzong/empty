关系数据库在组合多个二级索引过滤结果（`BitmapAnd` / `BitmapOr`）并顺序扫描堆页时，采用有界内存的位图数据结构（参考 PostgreSQL `TIDBitmap / TBM` 架构）：每个命中的物理堆页记录一个精确页项（Exact Page，保存页内每个元组偏移 `OffsetNumber` 的位图）；一旦位图总内存占用突破 `work_mem` 上限，引擎绝不 OOM，而是将部分精确页项降级压缩为粗粒度的有损块项（Lossy Chunk，每 1 bit 仅代表整张物理堆页可能包含匹配行，丢弃页内具体偏移信息），在扫描器迭代返回时，对 Exact 页直接定位具体元组偏移，而对 Lossy 页设置 `recheck = true` 标志指示执行器扫描该页全部可见元组并重新求值原始过滤谓词。请为关系数据库执行器实现一套可嵌入的 C++17 有损位图堆扫描（TBM）与集合组合库（纯标准库，`-Wall -Wextra -Wconversion -Werror`）。核心需求：1）实现带精确内存字节上限 `max_bytes` 的 `TIDBitmap`（支持 `Exact Page` 与 `Lossy Chunk` 混合共存），动态插入 `(BlockNumber, OffsetNumber)` 超限时按确定性策略将精确页降级为有损块并释放内存，保证任何时刻驻留内存不超过 `max_bytes`；2）严格实现有损感知的 `TBMUnion`（`BitmapOr`：任一输入为 Lossy 则结果页必为 Lossy）与 `TBMIntersect`（`BitmapAnd`：Exact 与 Exact 精确按位与、Exact 与 Lossy 相交保留 Exact 偏移但维持必要 `recheck` 语义、Lossy 与 Lossy 按页号求交保留 Lossy）；3）实现按物理页号严格升序吐出页结果的顺序扫描迭代器，并与全量暴力扫描基准比对，确保在任意严苛 `max_bytes` 降级下**零假阴性**且精确统计 Exact/Lossy 页占比与重检触发次数。测试须覆盖内存紧缩触发多轮降级、`BitmapAnd/Or` 全部四类 Exact/Lossy 组合语义以及极限小 `work_mem` 下的正确性。

## 实现概览

- `include/tbm/tbm.hpp`：纯 C++17 标准库头文件，提供 `tbm::TIDBitmap`、`tbm::TBMUnion`、`tbm::TBMIntersect` 和按 `BlockNumber` 升序合并输出的 `TIDBitmap::PageCursor`。
- `include/tbm/heap_scan.hpp`：确定性合成堆、全量暴力扫描基准、带 `recheck` 计数的 `scan_bitmap_heap`。
- `tests/test_tbm.cpp`：单元语义、多轮降级、四类 Exact/Lossy 组合、逐插入内存不变量、108 组随机紧缩暴力比对。
- `bench/tbm_bench.cpp`：256 页 × 64 偏移的可复现基准，输出 Exact/Lossy/Chunk/Range、降级轮次和重检次数。

## 构建与验证

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j2
ctest --test-dir build --output-on-failure
./build/tbm_bench
```

两个 CTest 目标均使用 `-Wall -Wextra -Wconversion -Wshadow -Wpedantic -Werror`。也可用 sanitizer 构建：

```bash
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer -g"
cmake --build build-asan -j2
ASAN_OPTIONS=detect_leaks=0 ./build-asan/tbm_tests
```

## 数据结构与预算策略

- Exact Page 以 `std::map<BlockNumber, ExactPage>` 保存；`ExactPage::offsets` 是按 64 位字压缩的 `OffsetNumber` 位图，偏移按 PostgreSQL 惯例从 1 开始。
- Lossy Chunk 每 64 个连续物理页组成一组，`LossyChunk::page_bits` 的第 `k` 位表示对齐基址 `base + k` 页可能包含匹配行。多个降级页落入同一 Chunk 时会合并位。
- `memory_bytes()` 计入 map 节点保守开销、Exact 位图容量、Chunk/Range 向量容量；每次公开插入或显式标记后执行 `enforce_budget()`，保证记账内存回到 `max_bytes` 内。
- 降级选择是确定性的：优先降级位图容量最大的 Exact Page；容量相同时选择 `BlockNumber` 最小者。每次降级释放该 Exact map 节点和偏移位图，并把页号写入 Chunk。
- 当所有 Exact 页均已降级但 Chunk 记录数仍超过预算时，库会把有损覆盖合并为一个 `LossyRange [first, last]`；预算小到连一个区间都无法记账时，使用 `universal_lossy` 安全兜底，表示所有物理页都需重检。这些更粗粒度表示只会增加重检，不会丢弃已知候选页，因此保持零假阴性。

## 组合语义

| 操作 | 左 | 右 | 结果 |
| --- | --- | --- | --- |
| `TBMUnion` | Exact | Exact | 同页偏移位图按位 OR，保留两侧 `recheck` |
| `TBMUnion` | Exact/Lossy 任一为 Lossy | 同页结果为 Lossy |
| `TBMIntersect` | Exact | Exact | 偏移位图按位 AND；空集不产出页；`recheck` 取 OR |
| `TBMIntersect` | Exact | Lossy | 保留 Exact 侧偏移，输出 Exact 页但 `recheck=true` |
| `TBMIntersect` | Lossy | Exact | 保留 Exact 侧偏移，输出 Exact 页但 `recheck=true` |
| `TBMIntersect` | Lossy | Lossy | 按共同物理页号输出 Lossy 页 |

扫描器对普通 Exact 页只抓取位图中的偏移；对带 `recheck=true` 的 Exact 页逐候选元组重算谓词；对 Lossy 页扫描该堆页全部可见元组并重算原始谓词。`ScanCounters` 分别统计页结果、Exact/Lossy 页、Exact recheck 页、重检页触发次数、抓取元组数和谓词重检次数。

## 嵌入示例

```cpp
#include "tbm/tbm.hpp"

using namespace tbm;

TIDBitmap left(4096);
left.add(BlockNumber{10}, OffsetNumber{1}, false);
left.add(BlockNumber{10}, OffsetNumber{5}, false);

TIDBitmap right(4096);
right.mark_lossy(BlockNumber{10});

TIDBitmap result = TBMIntersect(left, right, 4096);
auto cursor = result.pages();
TIDBitmap::PageCursor::Page page;
while (cursor.next(page)) {
    if (page.lossy) {
        // 扫描 page.block 的全部可见元组并重新求值谓词。
    } else {
        page.offsets->for_each([&](OffsetNumber offset) {
            // 抓取 (page.block, offset)；page.recheck 为 true 时重算谓词。
        });
    }
}
```
