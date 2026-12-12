# PS Column Store

一个使用 C++20 实现的持久化列式追加与范围过滤库，面向本地分析型引擎直接静态链接。它解决三个问题：

- 多线程并发批量写入时，以“完整批次帧”为提交单位，保证重启后所有列的行数、行号和列内数据严格对齐。
- 后台压缩归档通过不可变段、检查点和目录切换完成；前台查询只获取共享快照，不被归档 I/O 或压缩阻塞。
- 整数 Delta/VarInt、通用 LZ77 和分块校验显著降低磁盘占用；崩溃或尾部损坏时按 CRC 与长度边界截断到最后一个完整帧。

## 构建与测试

要求 C++20 编译器和 CMake 3.16+。

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

主要产物：

- `build/libps_column_store.a`：可直接链接的静态库。
- `build/ps_column_store_tests`：功能、压缩、并发对齐和尾部截断测试。
- `build/ps_crash_recovery_test`：三轮真实 `fork + SIGKILL` 写入恢复测试。
- `build/ps_query_benchmark`：千万行范围过滤与归档并发基准。

已在本机验证：

- `ctest`：2/2 通过。
- `ASan + UBSan` 下单元测试和 `SIGKILL` 恢复测试通过。
- `TSan` 下并发追加、后台归档和并发查询测试通过。

## 快速使用

```cpp
#include "ps_column_store/column_store.hpp"

using namespace ps_column_store;

int main() {
  StoreOptions options;
  options.sync_each_append = true;
  options.start_background_archive = true;
  options.background_archive_interval = std::chrono::milliseconds(500);
  options.archive_wal_bytes = 16ULL * 1024 * 1024;

  Store store("./column-data", options);

  std::vector<int64_t> id = {1, 2, 3};
  std::vector<int64_t> score = {10, 20, 30};
  std::vector<std::string> name = {"a", "b", "c"};

  BatchBuilder batch;
  batch.add_int64("id", id)
       .add_int64("score", score)
       .add_string("name", name);
  store.append(std::move(batch).build());

  std::vector<Predicate> predicates = {
      Predicate::between("score", 10LL, 30LL),
      Predicate::equal("name", std::string("b"))
  };

  QueryResult result = store.query(predicates);
  // result.row_ids 是全局行号；result.columns 按投影列返回。
  uint64_t count = store.count(predicates);

  store.start_background_archive(std::chrono::milliseconds(250));
  store.archive();  // 也可显式触发一次归档
}
```

`Store` 的追加和查询方法均可由多线程同时调用；每个写入线程应构造自己的 `Batch` 或 `BatchBuilder`。

## 持久化与崩溃对齐

存储目录包含：

```text
<store>/
  store.lock          # 进程间排他锁，进程被杀后由内核释放
  catalog.log         # 归档/WAL 代际切换检查点帧
  wal-000001.wal      # 追加批次帧日志
  wal-000002.wal      # 归档切换后的新 WAL 代际
  archive-1.arc       # 合并压缩后的不可变归档段
  tmp/                # 归档临时文件
```

每次 `append` 将一个批次的所有列编码到同一个带长度、版本和 CRC32 的帧中：

1. 调用线程并行完成列复制、压缩和排序范围索引构建。
2. 提交互斥区分配单调 sequence 和全局行偏移，串行追加完整帧。
3. `fsync` WAL 后才把批次加入内存目录并返回。
4. 重启时扫描帧头长度和 payload CRC；遇到半截帧、CRC 错误或非法长度时，将日志截断到最后一个完整帧末尾。

因为不存在“每列一个文件、分别追加”的布局，一个批次不会出现某列已写、另一列半写的行号撕裂。损坏尾部会被安全截断；随后可继续追加。

## 后台归档与查询

归档流程不修改正在被查询的旧段：

1. 取当前已提交 WAL 批次快照，合并为一个不可变 `ArchiveSegment`。
2. 写入 `tmp/archive-*.tmp`，`fsync` 后原子 `rename` 为 `archive-*.arc`。
3. 在追加互斥区内复制未归档帧到新的 WAL 代际，并向 `catalog.log` 追加检查点。
4. 检查点 `fsync` 后，原子替换内存目录：移除已归档 WAL 批次，加入归档段。
5. 删除旧 WAL 并 `fsync` 目录；崩溃在任意步骤都可通过重放 catalog 和扫描 WAL 恢复到一致状态。

查询时在目录读锁内复制当前 `shared_ptr<Source>` 快照，然后释放锁。归档线程只在发布目录时短暂持有写锁；重型合并、压缩和文件 I/O 均不阻塞前台查询。

## 范围过滤性能

每个数值列和字符串列在批次/归档段内维护排序键与排序位置映射。范围谓词通过二分查找得到候选区间，并用位图做单列或多列 AND；查询不需要扫描未命中的列数据。

在当前容器（16 CPU、Release、C++20）上，使用以下命令自测 1000 万行、两个 `int64` 列、8 个写入线程、每批 10 万行：

```bash
./build/ps_query_benchmark \
  --rows=10000000 --queries=5000 --warmup=500 \
  --mode=count --shape=single --sync=1
```

代表性结果：

- 选择率约 1% 的单列范围：P50 `0.401 ms`，P95 `0.756 ms`，P99 `1.043 ms`。
- 两个均约 1% 的范围谓词：P99 `1.291 ms`。
- 原始逻辑数据约 `152.588 MiB`，归档后目录数据约 `28.516 MiB`，约为原始大小的 `18.7%`。
- 测量期间归档线程正在执行；基准会在第 200 次查询打印 `archive_in_progress=1`。

不同机器、磁盘和并发负载会有差异；基准程序支持 `--queries`、`--warmup`、`--mode=count|ids|values`、`--shape=single|multi` 和 `--overlap=0|1`。

## 代码结构

- `include/ps_column_store/column_store.hpp`：公共 C++20 API。
- `src/store.cpp`：`Store`、并发提交、查询位图、后台归档和恢复编排。
- `src/public_api.cpp`：`BatchBuilder` 与谓词工厂。
- `src/ps_codec.cpp`：CRC32、VarInt/Delta、LZ77、列式序列化和谓词求值。
- `src/ps_frame.cpp`：带 CRC 的帧日志扫描、追加和尾部截断。
- `tests/`：单元测试与真实 `SIGKILL` 恢复测试。
- `bench/query_benchmark.cpp`：千万行延迟和压缩空间基准。

该库不依赖第三方压缩或索引库，只使用 C++20、POSIX 文件锁/`pread`/`fsync` 和线程库。
