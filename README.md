# Manifest Kernel — C++20 在线清单压实与崩溃对账

一个无第三方依赖、可嵌入存储引擎的 C++20 内核，用于解决长期运行后 Manifest 追加日志膨胀、
在线压实切换、掉电后指针/清单不一致，以及数据目录孤儿文件残留问题。

## 能力边界

- 紧凑重写：把成千上万条 `Add/Remove` 清单帧折叠为一个带校验的快照清单。
- 在线切换：压实期间读线程可继续读取已发布视图；写操作在最终切换临界区追补增量帧。
- 双指针协议：`pointer.primary` 与 `pointer.backup` 均通过同目录临时文件、`fsync`、
  原子 `rename` 和目录 `fsync` 发布。
- 崩溃恢复：校验指针基础前缀和清单帧 CRC；主指针失败时使用备份指针，再失败则扫描全部
  `manifest-<generation>`，选择代次最高的有效清单；无有效清单时 fail-closed。
- 孤儿对账：按活动清单中的相对路径核对数据文件，清理未引用托管数据、临时/半成品文件，
  批量 unlink 后 fsync 父目录，并写入 `reconcile.log` 审计摘要。
- 故障注入：内置 20 个确定性崩溃点，可用环境变量让独立子进程在指定持久化边界以 `_exit(137)`
  模拟进程/掉电中断，随后在新进程中恢复、对账、继续压实。

当前实现面向 Linux/POSIX（`mkstemp`、`rename`、`fsync`、`O_DIRECTORY`、线程）。

## 目录结构

- `include/manifest_kernel/manifest.hpp`：清单条目、状态、统一帧编解码。
- `include/manifest_kernel/pointer.hpp`：双指针记录与原子指针存储。
- `include/manifest_kernel/recovery.hpp`：候选指针/扫描恢复与代次选择。
- `include/manifest_kernel/reconciler.hpp`：启动孤儿文件对账清扫。
- `include/manifest_kernel/manager.hpp`：线程安全的嵌入门面和在线压实编排。
- `src/`：CRC32、POSIX 持久化、编解码、恢复、对账和管理器实现。
- `tests/test_core.cpp`：编解码、损坏检测、并发读、回退、尾帧、GC、对账测试。
- `tests/stress.cpp`：长稳压测程序。
- `tests/fault_harness.cpp`：`setup/compact/recover` 故障矩阵驱动工具。
- `scripts/run_fault_matrix.sh`：18 个断电/清扫注入场景矩阵。
- `scripts/run_checks.sh`：配置、构建并运行 CTest。
- `scripts/run_sanitizers.sh`：ASan+UBSan 与 TSan 校验流程。

## 磁盘协议

### Manifest 文件

文件名固定为 `manifest-<generation>`，例如 `manifest-21`。

文件由 64 字节 Little-Endian 文件头和若干帧组成：

- 文件头：magic、格式版本、头长度、generation、sequence、帧数、header CRC32。
- 帧头：type、payload length、sequence、payload CRC32、frame-header CRC32（24 字节）。
- 帧类型：
  - `Snapshot`：完整排序后的活动条目；
  - `AddEntry`：新增或更新一个数据文件条目；
  - `RemoveEntry`：删除一个条目。

紧凑压实输出只包含文件头和一个 `Snapshot` 帧。正常运行期间的后续元数据变更以追加帧方式
持久化；恢复时先应用快照，再按 sequence 应用后续帧。追加中途的不完整尾帧会被识别并忽略，
完整帧的 CRC 错误则判定为清单损坏。

### 双指针

`pointer.primary` 和 `pointer.backup` 是带 CRC 的二进制指针记录，包含：

- generation、角色/slot；
- 目标清单文件名；
- 切换时紧凑基础字节数和基础前缀 CRC32；
- 逻辑 sequence。

指针发布顺序：

1. 写 `manifest-<new-gen>.tmp-*`，写入全部字节、`fsync` 文件；
2. `rename` 为最终 `manifest-<new-gen>`，`fsync` 根目录；
3. 写新的 `pointer.primary.tmp-*`，fsync 后原子 `rename` 覆盖 `pointer.primary`，fsync 目录；
4. 将旧主指针记录轮转写入 `pointer.backup`，同样原子发布并 fsync 目录；
5. GC 不再被双指针引用且不在最新两代中的旧清单和陈旧临时元数据。

指针中的 CRC 覆盖切换时的紧凑基础前缀；清单后续追加帧不改变该前缀，因此恢复时可同时支持
追加日志增长和指针完整性校验。

### 恢复与清扫顺序

`ManifestManager::open()` 调用 `ManifestRecovery::recover()`：

1. 读取并校验两个指针记录自身 CRC；
2. 校验指针目标存在、基础前缀 CRC、清单头 generation；
3. 完整解码清单帧；
4. 扫描所有精确命名的 `manifest-<digits>` 作为额外候选；
5. 选择 generation 最高且校验通过的候选；同代次优先 primary、backup、scan；
6. 所有候选无效时抛出 `NoValidManifest`，不会猜测或创建空清单覆盖现场。

之后调用 `reconcile_orphans()`：

- 清单条目名视为根目录下的相对路径；
- 递归枚举普通文件，跳过 `manifest-*`、`pointer.*`、审计日志和受保护前缀；
- 清单引用的文件保留；
- 常见数据扩展名（`.sst/.ldb/.db/.dat/.data/.tbl`）、`data/` 前缀或 `data-` 前缀下的
  未引用文件判定为孤儿；
- `.tmp/.partial` 等半成品文件按临时文件清理；
- 删除按父目录批量执行，完成后 fsync 所有受影响目录；
- 默认追加一行 JSON 摘要到 `reconcile.log`。

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure
```

CTest 注册三个目标：

- `manifest_core`：9 组集成/边界测试；
- `manifest_stress_smoke`：20 轮、300 文件、每轮 200 操作、2 读线程；
- `manifest_fault_matrix`：18 个崩溃点和恢复后验证。

## 嵌入示例

```cpp
#include "manifest_kernel/manager.hpp"

using namespace mk;

auto manager = ManifestManager::open("/var/lib/my-engine");

ManifestEntry entry;
entry.file_id = 1001;
entry.name = "data-001001.sst";
entry.size = 4096;
entry.checksum = 0x12345678;
entry.level = 3;
manager->add_file(entry);  // 持久化 AddEntry 帧并更新内存视图

const ManifestView view = manager->view();  // 线程安全的一致拷贝

const CompactionResult compacted = manager->compact();
// compacted.new_generation、new_manifest_bytes、obsolete_manifests_removed ...

ReconcileOptions options;
options.dry_run = false;
options.write_audit_log = true;
const ReconcileReport report = manager->reconcile_orphans(options);
```

也可以只使用低层 `ManifestCodec`、`PointerStore`、`ManifestRecovery` 和
`reconcile_orphan_files()` 接入已有引擎的文件布局。

## 压测与故障注入

常规压测：

```bash
./build/mk_stress --rounds 200 --files 5000 --ops 1000 --readers 4
```

故障矩阵：

```bash
bash scripts/run_fault_matrix.sh "$PWD/build/mk_fault_harness"
```

单独复现某个崩溃点：

```bash
d="$TMPDIR/manual-fault"
./build/mk_fault_harness setup "$d" --files 128 --orphans 32 --ops 400
./build/mk_fault_harness compact "$d" --rounds 2
MANIFEST_KERNEL_FAULT_POINT=before_pointer_rename \
  ./build/mk_fault_harness compact "$d" --rounds 1   # 预期退出码 137
./build/mk_fault_harness recover "$d" --reconcile --verify --expect 128
./build/mk_fault_harness compact "$d" --rounds 2
./build/mk_fault_harness recover "$d" --reconcile --verify --expect 128
```

可用崩溃点包括：`manifest_temp_fsynced`、`before_manifest_rename`、
`after_manifest_rename`、`after_manifest_dir_fsync`、`pointer_temp_fsynced`、
`before_pointer_rename`、`after_pointer_rename`、`after_pointer_dir_fsync`、
`backup_pointer_temp_fsynced`、`before_backup_pointer_rename`、
`after_backup_pointer_rename`、`after_backup_pointer_dir_fsync`、
`before_obsolete_manifest_delete`、`after_obsolete_manifest_delete`、
`recovery_after_pointer_load`、`recovery_after_manifest_decode`、
`before_orphan_delete`、`after_orphan_delete`，以及追加边界
`before_manifest_append`、`after_manifest_append_fsync`。

## 已执行验证

- 普通 Debug 构建：`mk_core_tests` 9 组测试、76 项检查全部通过。
- 压测冒烟：20 轮压实、4000 次清单追加、10336 次并发视图读取；清除 76 个孤儿和 24 个临时文件；
  重开后再次对账为零删除。
- 大规模压测：2000 个活动文件、80 轮压实、40000 次合并记录追加、237065 次并发读取；
  清除 500 个孤儿和 24 个临时文件，删除 79 个旧清单，重开与幂等对账通过。
- 断电矩阵：18 个注入场景在普通构建和 ASan+UBSan 构建下均为 `PASS=18 FAIL=0`；
  每个场景崩溃后都能恢复到 128/96 个预期条目，随后继续压实和对账成功。
- 内存消毒：`-fsanitize=address,undefined` 下核心测试、压测冒烟和完整故障矩阵无报告；
  `-fsanitize=thread` 下包含 4 读线程并发压实的核心测试无数据竞争报告。

注：本沙箱中 LeakSanitizer 因 ptrace 限制无法初始化，因此 ASan 运行时设置
`ASAN_OPTIONS=detect_leaks=0`；AddressSanitizer 的越界/释放后使用等检查仍然启用。
