# pslot：C++20 持久化定长槽位元数据库

`pslot` 是一个可嵌入的 Linux C++20 静态库，用于块设备虚拟化缓存层的定长槽位池管理。它提供多线程分配、单槽/批量释放、CRC 保护的 WAL、原子位图检查点和崩溃后自动恢复，目标是在 `SIGKILL`、进程崩溃、检查点写入中断和 WAL 尾部半写后，仍保持“位图置位数 = 已分配计数 = 空闲栈大小”，并且不发生同一槽位双重分配或空闲槽泄漏。

## 核心保证

- **零竞态**：分配、释放、WAL 追加、位图和空闲栈更新都在同一把库内互斥锁下完成；批量操作先整体校验再提交。跨进程通过 `flock(LOCK_EX)` 防止同一目录被两个数据库实例打开。
- **崩溃可恢复**：WAL 每条记录包含长度、LSN、类型、槽位 ID、载荷长度和 CRC32；恢复时从最后一个完整有效记录之后截断半写/损坏尾部，再重放检查点之后的记录。
- **检查点原子性**：位图检查点先写 `pslot.checkpoint.tmp`，`fdatasync` 后 `rename` 为 `pslot.checkpoint`，再 fsync 目录；崩溃只会看到旧检查点或新检查点，不会看到半写主检查点。
- **计数自洽**：恢复后以重放得到的位图为唯一权威，重新计算置位数并重建完整空闲栈，而不是信任旧的空闲计数。
- **批量原子性**：`release_batch` 先检查所有 ID、范围、分配状态和批次内重复；任一 ID 非法时不写 WAL、不修改状态。
- **高性能**：单槽快路径直接使用回收的空闲栈，无动态分配；WAL 记录复用缓冲区。Release + `--pin` 下，默认 100 万次 `allocate/release` 槽位操作约 `0.48s`，即约 `2.08M ops/s`；每 10 万条 WAL 记录做一次检查点时约 `1.87M ops/s`，均高于 `900,000 ops/s` 目标。

## 目录布局

```text
<database-dir>/
├── pslot.meta                 # 格式版本、槽位总数和元数据 CRC
├── pslot.lock                 # flock 单实例锁
├── pslot.wal                  # CRC 帧化追加日志
├── pslot.checkpoint           # 原子发布的位图检查点
├── pslot.checkpoint.tmp       # 检查点临时文件（崩溃后启动时清理）
└── pslot.wal.compact.tmp      # WAL 压缩临时文件（崩溃后启动时清理）
```

## 构建与测试

要求 CMake ≥ 3.16、支持 C++20 的编译器和 Linux/POSIX 环境。

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

CTest 包含：

- `unit_tests`：基本分配/释放、持久化重开、WAL 半写与 CRC 损坏、检查点回放、自动检查点、16 线程压测和文件锁。
- `crash_recovery`：启动 4 线程崩溃工作进程，在检查点线程运行期间随机等待后 `kill -9`，连续 12 轮重启校验、分配全部空闲槽、释放全部已恢复槽并再次重开。

手工强杀压力测试可增加轮数：

```bash
PSLOT_CRASH_ITERATIONS=50 \
PSLOT_CRASH_ROOT="$TMPDIR/pslot-crash-long" \
bash tests/crash_recovery.sh \
  build/pslot_crash_worker \
  build/pslot_verify
```

Sanitizer 验证已执行：

```bash
cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS='-fsanitize=thread -g -O1' \
  -DCMAKE_EXE_LINKER_FLAGS='-fsanitize=thread'
cmake --build build-tsan -j
./build-tsan/pslot_tests

cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS='-fsanitize=address,undefined -g -O1' \
  -DCMAKE_EXE_LINKER_FLAGS='-fsanitize=address,undefined'
cmake --build build-asan -j
ASAN_OPTIONS=detect_leaks=0 ./build-asan/pslot_tests
```

ThreadSanitizer、AddressSanitizer 和 UndefinedBehaviorSanitizer 下单元测试均为 0 失败；TSan 未报告库代码数据竞争。

## 快速嵌入

公共头文件为 `include/pslot/slot_database.hpp`，库目标为 `pslot_core`。可将本仓库作为 `add_subdirectory` 引入：

```cmake
add_subdirectory(path/to/pslot)
target_link_libraries(your_cache_service PRIVATE pslot_core)
```

最小用法：

```cpp
#include <pslot/slot_database.hpp>

int main() {
    pslot::Config config;
    config.directory = "/var/lib/block-cache/pslot";
    config.slot_count = 1'048'576;
    config.checkpoint_every_records = 100'000;

    auto db = pslot::SlotDatabase::open(config);

    const std::uint64_t slot = db->allocate();
    // 在这里把 slot 映射到对应的定长缓存槽。

    std::vector<std::uint64_t> batch = db->allocate_batch(64);
    db->release_batch(batch);
    db->release(slot);

    db->checkpoint();
    db->sync_wal();
}
```

## API 摘要

- `static std::unique_ptr<SlotDatabase> open(Config)`：创建或恢复数据库；`Config::slot_count=0` 时沿用已有 `pslot.meta` 中的数量。
- `std::uint64_t allocate()`：分配一个空闲槽，池满抛出 `SlotErrorCode::SlotExhausted`。
- `std::vector<std::uint64_t> allocate_batch(std::uint64_t count)`：一条 WAL 记录原子分配一批槽。
- `void release(std::uint64_t slot)`：释放单个已分配槽。
- `std::size_t release_batch(std::span<const std::uint64_t>)`：校验并批量释放；重复或非法 ID 整体拒绝。
- `void checkpoint()`：快照一致位图、写原子检查点、发布后压缩 WAL。
- `void sync_wal()`：对 WAL 执行 `fdatasync`。
- `start_periodic_checkpoint(std::chrono::milliseconds)` / `stop_periodic_checkpoint()`：后台周期检查点。
- `allocated_count()`、`free_count()`、`is_allocated(id)`、`allocated_slots()`。
- `verify_integrity()`：检查位图 popcount、已分配计数和空闲栈集合是否完全一致。
- `recovery_report()`：返回检查点序号、重放/跳过记录数和截断字节数。
- `close()`：停止后台线程、fsync WAL、关闭描述符并释放文件锁；析构函数也会调用。

## 性能基准

基准把一次 `allocate()` 或一次 `release()` 计为一个槽位操作；`--batch N` 时每个槽的分配和释放都计入操作数。

```bash
# 单核、绑定 CPU 0、50 万对 = 100 万次槽位操作
./build/pslot_benchmark --pin --iterations 500000

# 每 10 万条 WAL 记录触发一次检查点
./build/pslot_benchmark --pin --iterations 500000 --checkpoint-every 100000

# 大批量提交；一次批量 WAL 记录对应 10000 个槽，且每条记录后 fdatasync
./build/pslot_benchmark --batch 10000 --iterations 10 --fsync-each --target 1
```

本仓库标准 Release 构建中的实测输出：

```text
ops_per_sec=2.08462e+06 operations=1000000 integrity_ok=1
BENCH_TARGET_PASS target=900000

ops_per_sec=1.87089e+06 operations=1000000 checkpoint_every=100000 integrity_ok=1
BENCH_TARGET_PASS target=900000

batch=10000 fsync_each=1 operations=200000 ops_per_sec=3.25625e+06
BENCH_TARGET_PASS target=1
```

基准进程在速率低于 `--target`（默认 900000）时返回非零，可直接接入 CI 性能门禁。

## 崩溃恢复状态机

1. 获取目录和 `pslot.lock` 排他锁，清理上次崩溃遗留的临时文件。
2. 校验 `pslot.meta` 的 magic、版本、槽位数和 CRC。
3. 若 `pslot.checkpoint` 完整且 CRC 正确，加载位图和检查点 LSN；否则从空位图开始。
4. 扫描 `pslot.wal` 的长度前缀和完整记录：magic、长度、载荷长度、CRC 任一不合法即停止，截断到最后一个完整记录并 fsync。
5. 跳过 LSN 不大于检查点 LSN 的旧记录；按顺序重放之后的 `allocate`/`release`。
6. 用位图 `popcount` 重算已分配数，扫描全部槽位重建唯一空闲栈。
7. 运行期间的检查点保存当前位图和 WAL 结束偏移；检查点发布后，将检查点之后的 WAL 尾部复制到压缩文件并原子替换，或在没有尾部时截断 WAL。

因此，强杀发生在任意阶段都不会留下“内存已分配但日志不完整”的跨重启状态：完整记录会被重放，半写记录会被丢弃，检查点与 WAL 的 LSN 边界保证不重复应用。

## 持久性配置建议

- 默认 `fsync_wal_each_commit=false`：每次变更仍在返回前完成一次完整 `write()`，记录进入内核页缓存；这覆盖 `SIGKILL`、进程崩溃和容器重启，也是上述 2M ops/s 基准使用的路径。
- 对正常运行中的掉电窗口，使用后台周期检查点或在批次边界调用 `checkpoint()` / `sync_wal()`；检查点文件和目录均有 fsync/rename 屏障。
- 若要求每次 `allocate()`/`release()` 成功返回都立即跨越存储媒体持久屏障，设置 `Config::fsync_wal_each_commit=true`。该模式受 `fdatasync` 延迟限制，本环境单槽约数百到数千 ops/s；大批量 `allocate_batch()`/`release_batch()` 可将一次 fsync 摊到数千至数万槽，仍可获得很高的槽位吞吐。
