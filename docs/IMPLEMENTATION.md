# LTO/LTFS 双分区顺序归档核心库

`lto_archive` 是仅依赖 C++17 标准库的可嵌入静态库。公开头文件位于
`include/lto_archive/`，实现位于 `src/`，覆盖任务要求的完整测试位于
`tests/test_lto_archive.cpp`。CMake 已为库和测试启用
`-Wall -Wextra -Wconversion -Werror`。

## 构建与测试

```bash
cmake -S . -B build
cmake --build build -j2
ctest --test-dir build --output-on-failure
```

也可以直接运行：

```bash
./build/lto_archive_tests
```

测试在 `TMPDIR/lto_archive_tests/` 下创建独立介质目录；若没有 `TMPDIR`，
则在当前工作目录下创建 `lto_archive_tests/`。

## 快速使用

```cpp
#include <lto_archive/archive.hpp>

using namespace lto_archive;

ArchiveConfig config;                 // config.block_size 默认 4096
auto engine = ArchiveEngine::openOrCreate("./tape-root", config);

engine->writeFile("small.txt", std::string("hello tape"));
engine->appendFile("large.bin", chunkA);
engine->appendFile("large.bin", chunkB);
engine->writeAt("large.bin", 1234, replacement);

auto history = engine->openGeneration(2);   // 沿 backpointer 链定位
Bytes oldData = history->readFile("large.bin");
ReclaimReport report = history->reclaimReport();

// report.dead_data_bytes / report.total_data_bytes / report.dead_ratio()
```

无文件系统场景可使用 `TapeMedia::inMemory()`。高级嵌入方也可以实现
`IBlockStore` 或 `IMutableBlockStore`，再构造 `TapeMedia` 与
`ArchiveEngine(TapeMedia&)`。

## 物理布局与恢复语义

- 两个分区均由定长块组成，默认块大小为 4096 字节；测试使用 128、256、512
  字节以强制产生多块和多区段布局。
- 数据分区 `TapePartition` 只提供顺序追加。`TapePartition::writeBlockAt()`
  仅允许写入当前末尾位置；对已有块或中间位置调用会抛出
  `IllegalWriteError`。
- Filemark 是一个定长块，包含 `"LTFM"` magic、格式版本、帧长度、块序号和
  CRC32；`TapeMedia::locate(PartitionId, block_pos, byte_offset)` 支持按
  `(partition, block_pos)` 定位。
- 每个提交的物理顺序为：
  1. 文件数据 Extent 的定长块；
  2. 数据尾 Filemark；
  3. 序列化 `IndexRecord` 占用的一个或多个定长块；
  4. 提交尾 Filemark；
  5. 覆盖写入索引分区中的最新快照。
- `Extent` 精确保存 `(file_offset, start_block, byte_offset, byte_count)`。
- `IndexRecord` 保存严格递增的 `generation`、数据分区中的 `self_pointer`、
  指向前一索引块的 `backpointer`，以及 magic、wire length 和 CRC32。
- 挂载时扫描数据分区中的全部有效索引块，沿 `backpointer` 建立根到最新世代
  的链，并校验世代严格递增和指针衔接。
- 若索引分区缺失、CRC 损坏或世代落后于数据分区最新索引，挂载会用数据分区
  最新一致索引重写索引分区，并在 `MountReport::index_recovered` 中报告。
- 最新已提交索引及其提交尾 Filemark 之后的孤立数据、Filemark 或不完整索引块
  会被截断；`MountReport::orphan_truncated` 和 `truncated_blocks` 记录修复。

## 历史世代与死区统计

- `ArchiveEngine::openGeneration(g)` 从目标世代沿 `backpointer` 回溯到根，
  再反转得到根到目标的前缀链；返回的 `GenerationView` 是只读目录视图。
- 读取文件时按 `FileEntry::extents` 的追加顺序复制各 Extent；后写入且逻辑
  区间重叠的新 Extent 会覆盖旧数据，因此支持尾部追加和中间范围追加覆盖。
- `ReclaimReport` 按所有已提交 Extent 的唯一起始块汇总
  `total_data_bytes`。对目标世代中的每个文件，使用坐标扫描和活动 Extent
  序号栈计算每个物理 Extent 中仍被最新逻辑映射引用的字节；未被任何当前文件
  目录引用的 Extent（典型为已删除文件）全部计为死区。
- `dead_ratio()` 返回 `dead_data_bytes / total_data_bytes` 的浮点比例；
  测试同时断言精确字节数，避免只验证百分比近似。

## 测试场景

- 定长块号、Filemark、`(partition, block_pos)` 定位和非法中间覆写拒绝。
- 256 字节块下，约 8 KB 大文件由 5 个不连续 Extent 追加组成，并在偏移
  1234 处追加 500 字节覆盖区段；校验非连续块间距和覆盖后内容。
- 使用 `CrashIndexStore` 在数据分区第 4 代索引提交后、索引分区首次覆盖前
  抛出模拟掉电；重新挂载后报告索引世代从 3 恢复到 4，并校验 alpha/beta
  内容；再次挂载无需恢复。
- 直接在已提交第 2 代后追加 5000 字节孤立数据和 Filemark；重新挂载精确
  截断 21 个块，保留第 2 代文件内容和 Filemark 边界。
- 第 1 至第 6 代覆盖空目录、初始写入、追加、局部覆盖、新建文件和删除文件；
  逐代读取校验，并断言第 4 代死区为 12 字节、第 6 代删除 doc 后死区为
  1545/1622 字节。

## 验证记录

- 常规 CMake 构建与 CTest：全部通过。
- 使用 `-fsanitize=address,undefined` 构建并运行：全部通过。
- 库与测试均使用要求的严格警告参数编译，无 warning 或 error。
