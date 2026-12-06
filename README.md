# Titan 风格 BlobFile 废弃统计与并发 GC 重写库（C++17）

一套零第三方依赖、可嵌入的键值分离（TiKV Titan 架构风格）引擎组件。实现了
带 CRC32C 校验与块索引的不可变 `BlobFile` 格式、`BlobIndex` 编解码、大值分离 /
小值内联策略、基于 LSM Compaction 回调的废弃字节统计、快照感知的 GC 候选批次
选择，以及带乐观版本检查（Optimistic Write-Back）的并发 GC 重写协议。

编译选项按要求使用 `-Wall -Wextra -Wconversion -Werror`（工程额外启用
`-Wsign-conversion -Wshadow -Wnon-virtual-dtor -Wold-style-cast`），全新构建
零警告。

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

产物：

- `libtitan.a`：静态库，公开头文件在 `include/titan/`。
- `titan_unit_tests`：19 个单元 / 协议测试（CRC 已知向量、BlobIndex 编解码、
  BlobFile 写入/随机读/CRC 损坏检测、选择器批次语义、CAS 原语、确定性竞态注入、
  快照延迟清理、收敛回收率）。
- `titan_stress`：高并发压力测试，CTest 以 `--quick` 注册（约 6 秒）。

压力测试可选参数：

```bash
./build/titan_stress --quick                 # CTest 默认：320 keys / 8 writers / 6 readers / 2 GC
./build/titan_stress                         # 完整：512 keys / 10 writers / 8 readers / 20s
./build/titan_stress --duration-ms=10000 --keys=256 --writers=8 \
                     --readers=4 --gc-threads=2 --min-recovery=0.80
```

压力场景包含：8+ 个写线程交错执行大值覆盖 / 删除 / 小值内联写，6 个读线程持有
读快照随机读，周期线性一致性校验线程与全量指针完整性校验线程，2 个并发 GC 线程。
结束后释放全部快照、执行 GC 收敛，并严格断言：

- `zombie_findings == 0`：每个 key 的最终/周期校验值与测试侧线性化期望完全一致，
  零旧值复活；
- `read_errors == 0` 且 `VerifyAllBlobPointers()` 通过：每个 LSM 中的
  `BlobIndex` 都能定位到存在的文件、记录 CRC32C 正确、key 匹配，零悬空指针；
- `recovery = reclaimed_bytes / created_bytes >= 0.80`（实测 quick 模式
  ≈ 0.999，完整 20s 模式 ≈ 0.9998）；
- GC 回写路径确实发生：`cas_succeeded > 0`，并在确定性测试中强制
  `cas_conflict > 0` 的竞态分支。

 sanitizer 验证（可选）：

```bash
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer -g -O1"
cmake --build build-asan -j && ASAN_OPTIONS=detect_leaks=0 ./build-asan/titan_stress --quick
cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS="-fsanitize=thread -g -O1"
cmake --build build-tsan -j && ./build-tsan/titan_unit_tests
TSAN_OPTIONS=halt_on_error=1 ./build-tsan/titan_stress --quick \
  --duration-ms=2500 --keys=160 --writers=4 --readers=3
```

## 架构与核心 API

```
include/titan/
  crc32c.h          CRC32C (Castagnoli)，表驱动 + x86 SSE4.2 运行时派发
  coding.h          小端定长编解码
  status.h          Status / StatusCode
  blob_index.h      BlobIndex(file_number, offset, size) 版本化 CRC 编码；
                   LSM 值帧标签 kInline / kBlobIndex（区分小值内联与大值分离）
  blob_file.h       BlobFileWriter（顺序追加、块头回填、块索引、footer）
                   BlobFileReader（footer+块索引、按 BlobIndex 随机定位、Scan）
  blob_manager.h   文件号分配、活动写文件轮转、读者缓存、物理删除、字节计量
  lsm_store.h       线程安全最新版本 LSM；墓碑；废弃 BlobIndex 队列；
                   CompareAndSwapBlobIndex 乐观回写原语
  discard_stats.h   每文件 discardable_size 统计 + CompactionCallback 接口
  gc_selector.h     按 ratio / min_gc_batch_size / max_gc_batch_size 选批，
                   排除快照 pinned 文件
  snapshot.h        SnapshotManager（快照文件集钉住 + 原子“未钉住才删除”闸门）
  gc_engine.h       GC 扫描→校验→重写→CAS 回写→延迟物理清理
  titan_engine.h    门面 TitanEngine：Put/Get/Delete、快照、RunCompaction、RunGcOnce
```

最小用法：

```cpp
#include "titan/titan_engine.h"
using namespace titan;

TitanOptions options;
options.blob_directory = "/path/to/blob-dir";
options.blob_threshold = 128;          // >=128B 的值分离到 BlobFile
options.max_blob_file_size = 64ull << 20;
options.gc.batch.min_discard_ratio = 0.5;
options.gc.batch.min_gc_batch_size = 64ull << 20;
options.gc.batch.max_gc_batch_size = 1ull << 30;

TitanEngine engine(options);
engine.Open();

engine.Put("big-key", std::string(1024, 'x'));   // 写入 BlobFile，LSM 存 BlobIndex
engine.Put("small-key", "hello");                 // LSM 内联

std::string value;
engine.Get("big-key", &value);                    // 随机定位 + CRC32C 校验

engine.RunCompaction();                           // 排空失效索引 → 累计 discardable_size
GcRunReport report = engine.RunGcOnce();          // 选批 + 搬迁 + 乐观回写 + 清理
engine.RunGcToConvergence();                     // 反复压缩/GC 至收敛
```

## BlobFile 格式

所有多字节整数小端。文件 = `FileHeader(28B)` + 若干 `Block` + `BlockIndex`
+ `Footer(32B)`：

- FileHeader：magic `TITN`、版本、头长、file_number、块目标大小、flags、CRC32C。
- Block：`BlockHeader(16B)`（magic `TBLK`、payload_size、record_count、block_crc32c；
  CRC 覆盖头前 12 字节与整块 payload）+ 连续 Record。
- Record：`key_len u32 | value_len u32 | key | value | record_crc32c u32`；
  `BlobIndex.size` 即整条 Record 的字节数（含 CRC），`offset` 为 Record 起始。
  Record 在 `Add` 时立即落盘，块头在 `FlushBlock` 时回填最终长度/计数/CRC，
  因此发布出去的 `BlobIndex` 立即可随机读。
- BlockIndex：每块一条 24B 索引（offset/block_size/payload_size/count/crc），
  后接 count 与整段 CRC；Footer 含 magic `TITF`、index_offset/length、file_number、CRC。

读取路径：`BlobFileReader::Open` 校验 header/footer/index CRC 并建立块索引；
`ReadRecord(BlobIndex)` 用 `pread` 按 offset 读取并做长度 framing 与 Record CRC
校验（同一 fd 的位置读可被多线程并发调用）；`Scan` 经块索引顺序校验块/记录 CRC。
活动追加文件尚无 footer 时，`GetCachedReader` 回退到 `OpenRandomAccess`，
仅校验文件头即可按 `BlobIndex` 点读已追加记录（Range 检查每次 fstat 取最新大小）。

## 废弃统计与选批

上层 `LsmStore` 在 `Put/Delete` 替换活版本时把旧 `BlobIndex` 放入废弃队列；
`TitanEngine::RunCompaction()` 模拟 LSM Compaction 排空队列，并通过
`DiscardCompactionCallback`（实现 `CompactionCallback`）调用
`DiscardTracker::AddDiscard(file_number, index.size)` 累加每个 BlobFile 的
`discardable_size`。文件在分配与封板时都会注册大小，因此活动文件内的空洞也被统计。

`GcSelector::Select` 的确定性算法：

1. 过滤 `discardable_size==0`、`discardable_ratio < min_discard_ratio`、
   以及被任一活跃快照 pin 住的文件；
2. 按 `ratio desc → discardable_bytes desc → file_number asc` 排序；
3. 贪心装批：首个文件无条件入选（允许单个超 `max_gc_batch_size` 的大文件），
   其后文件在 `batch_bytes + size <= max_gc_batch_size` 时加入（装不下则尝试后续
   更小文件）；累计达到 `min_gc_batch_size` 目标即停止（`min=0` 时装满上限）。

## 并发 GC 与防僵尸复活协议

```
GC 扫描文件 F 的每条 Record R(key=K, index=old)
  → 读当前 LSM 中 K 的最新 entry
  → 若删除/墓碑/内联/当前 BlobIndex != old：记 stale，跳过
  → 否则 R 仍是最新版本：把 value 重写到新 BlobFile，得到 new
  → LsmStore::CompareAndSwapBlobIndex(K, expected=old, desired=new)
       kSwapped  ：回写成功，新指针生效
       kMismatch ：期间并发 Put/Delete 已移动指针 → 放弃回写
                   （新 BlobFile 中的副本成为孤儿，绝不安装，杜绝 Zombie Resurrection）
```

关键正确性机制：

- CAS 在 `LsmStore` 互斥锁内重新解码并比对当前 `BlobIndex`，关闭“校验后、
  回写前”的竞态窗口；GC 引擎自身用 `run_mutex_` 串行化并发 GC 趟次。
- 读路径 `TitanEngine::Get` 持有 `std::shared_mutex` 读闸；GC 物理删除旧文件前
  以独占方式获取同一读闸，等待所有在途点读完成并阻止新读在 unlink 后解析旧指针。
- `SnapshotManager` 的获取（记录当时全部文件号）与 `DeleteFileIfUnpinned`
  （在快照锁内检查 pin 集合并执行删除）原子互斥；被活跃快照引用的文件不会被选择，
  已处理完但仍被 pin 的文件进入 `processed_files_`，后续 GC 趟次重试清理，
  全部快照释放后物理 `unlink`。
- `BlobManager` 的读者缓存持有 `shared_ptr<BlobFileReader>`，即使文件被 unlink，
  在途读者仍持有打开的 fd（Linux 下 unlinked inode 可读），形成第二层悬空防护。

## 目录

- `include/titan/`、`src/`：库实现（静态库 `titan`）。
- `tests/test_framework.h`、`tests/test_util.h`：零依赖微型测试框架与 `$TMPDIR`
  临时目录/递归清理工具。
- `tests/test_*.cpp`：单元与确定性协议测试；`tests/test_stress.cpp`：并发压力测试。

说明：LSM 上层为线程安全的最新版本内存存储（含墓碑与废弃索引队列），BlobFile
数据持久化于 `blob_directory`；该库聚焦题目要求的 BlobFile 格式、废弃统计、
快照选批与并发 GC 回写协议，可作为真实 LSM（如 RocksDB/Titan）接入的嵌入组件。
