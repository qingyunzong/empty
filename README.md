# FFS 柱面组位图 / 分片升级 / 连续簇分配核心库

一个可嵌入的 C++17 实现，复刻经典 BSD Fast File System（FFS / UFS2）的核心分配机制：
柱面组（Cylinder Group, CG）分片位图与 `1..fpb-1` 连续空闲分片直方图、整块空闲簇
（Cluster）位图、小文件尾部分片的原地扩展 / 最佳桶搬迁 / 整块升级，以及
`OPT_TIME` ↔ `OPT_SPACE` 的按全局空闲比例动态切换。**仅依赖 C++ 标准库**，
使用 `-Wall -Wextra -Wconversion -Werror` 干净编译。

默认几何与题述一致：`fragment_size = 1024`（1 KiB 分片）、`frags_per_block = 8`
（8 分片组成 8 KiB 物理整块）。所有几何参数均可通过 `ffscore::Config` 调整。

## 目录结构

- `include/ffs/ffs.h` — 公共 API：`Config`、`BitMap`、`CylinderGroup`、`FfsCore`、`File`、`BlockDevice`
- `src/ffs.cpp` — 全部实现（位图、直方图增量维护、策略选择、尾部状态机、释放与校验）
- `tests/test_ffs.cpp` — 零依赖测试套件（内置断言框架，2200+ 项检查），由 CTest 注册
- `CMakeLists.txt` — 静态库 `ffs_core` + 测试可执行文件 `test_ffs`

> 命名空间为 `ffscore` 而非 `ffs`：Linux 的 `<strings.h>`（经 `<cstring>` 间接引入）
> 声明了 POSIX `ffs(int)` 函数，使用 `ffs` 命名空间会在严格警告下冲突。

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j
ctest --test-dir build --output-on-failure
# 或直接运行
./build/test_ffs
```

库与测试目标均强制使用 `-Wall -Wextra -Wconversion -Werror`。测试不依赖任何第三方框架。

## 核心模型

- **分片位图**：每个 CG 一张分片级位图（位为 1 表示空闲），覆盖 `block_count * frags_per_block` 个分片。
- **运行直方图**：对每个物理块扫描其分片，统计块内**极大连续空闲运行**长度 `L`：
  - `1 <= L < fpb`：计入 `histogram[L]`（对应 FFS `cg_frsum[L]` 桶）；
  - `L == fpb`（整块全空）：不计入直方图，由整块位图管理。
  - 每次分配/释放前后按块增量维护该块的直方图贡献，保证计数精确。
- **整块簇位图**：每个 CG 一张块级位图，位为 1 表示整块全空；支持 first-fit 与
  best-fit 连续块运行搜索（Cluster 分配），且一次簇分配严格落在单个 CG 内。
- **边界保证**：分片槽位搜索只在单块内枚举运行；`rangeFreeInBlock` 显式拒绝
  `first_frag + length > frags_per_block`，因此绝不可能分配跨整块边界的 `k` 连片分片。

## 尾部增长状态机（`FfsCore::appendFragments`）

设文件尾部已有 `m` 个分片、本次追加 `n` 个，目标长度 `T = m + n`：

1. 文件已带间接块（`has_indirect`）：禁止碎分片，按 `ceil(n / fpb)` 分配整块簇。
2. 无尾部：分配整块（`T / fpb`）+ 剩余分片尾（`T % fpb`）。
3. `T < fpb` 且同块紧邻后继分片空闲（含边界检查）：**原地扩展**（`InPlaceExtended`）。
4. 否则按当前策略在最佳匹配桶（最小的 `L >= T` 且 `hist[L] > 0`）寻找槽位：
   搬迁尾部数据（若提供 `BlockDevice`）、分配新运行、释放旧 `m` 分片
   （`RelocatedTail`，`File::relocations` 计数）。
5. `T == fpb`：尾部达到完整整块，强制升级——可原地填满则 `UpgradedInPlace`
   （尾部转为一个 `Extent`）；否则分配新的对齐整块、迁移并释放旧分片
   （`UpgradedRelocated`）。
6. `T > fpb`：先把当前尾部收口为整块（原地或搬迁升级），溢出部分再走步骤 2。

`attachIndirectBlock(File&)` 分配一个间接元数据块、置位 `has_indirect`，并强制把
现有碎分片尾升级为整块；之后该文件的所有追加都只消耗整块。

## 动态优化策略

每次分配/释放后 `evaluatePolicy()` 按全局空闲分片比例判定（整数比较，无浮点误差）：

- `OPT_TIME`（默认）：空闲比例跌破 `minfree_percent`（默认 8%）→ 切 `OPT_SPACE`；
  选择时优先文件所在 CG（尾部 / 最后一个 extent / 间接块）的同 CG first-fit，
  分片桶在 CG 内取最佳匹配，尽量原地 / 同柱面组连续。
- `OPT_SPACE`：在全部 CG 间取全局最紧的可用运行（最小桶长 / 最小块运行），
  优先塞满零散碎分片、避免拆分新整块。
- 恢复滞回：`OPT_SPACE` 下需空闲比例回升到 `minfree + recovery_margin`（默认 +2%）
  才切回 `OPT_TIME`，防止阈值抖动；`autoSwitchCount()` 记录自动切换次数。

也可通过 `setMode()` 手动指定策略，或直接调用 `findFragmentSlot()` / `findBlockSlot()`
在不修改状态的情况下查询两种策略的选址结果。

## 快速示例

```cpp
#include "ffs/ffs.h"
using namespace ffscore;

int main() {
    Config cfg;  // 1 KiB 分片 / 8 分片每块 / 4 CG x 32 块 / minfree 8%
    FfsCore fs(cfg);  // 纯分配核心；也可传入 BlockDevice* 以支持搬迁数据拷贝

    File f = fs.createFile();
    fs.appendFragments(f, 3);  // 3 分片小尾：CG0 块0 分片0，hist[5]++
    fs.appendFragments(f, 3); // 同块后继空闲 -> 原地扩到 6 分片
    fs.appendFragments(f, 2);  // 达到 8 -> 原地升级为完整整块 extent

    File big = fs.createFile();
    fs.appendFragments(big, 4);
    fs.attachIndirectBlock(big);  // 间接块 + 强制尾部升级为整块

    fs.releaseFile(f);
    fs.releaseFile(big);

    std::string error;
    if (!fs.verifyEmpty(&error)) {  // 全盘释放后位图全空、hist[1..7] 全 0
        return 1;
    }
}
```

带后端存储时实现 `BlockDevice`（或直接使用 `MemoryDevice`），尾部搬迁会自动按
分片字节偏移复制数据；不传设备时核心只维护分配状态，适合已有块设备 / 缓存层的嵌入式集成。

## 测试覆盖映射

| 要求 | 测试函数 |
| --- | --- |
| 分片位图 + `1..7` 直方图 + 最佳桶 + 整块 / 分片区分 | `testBitmapHistogramEngine` |
| 分片原地扩展、原地升级整块 | `testInPlaceExtensionAndUpgrade` |
| 禁止跨整块边界分配 / 边界增长触发搬迁 | `testCrossBlockBoundaryGrowth`、`testBitmapHistogramEngine` |
| 异地搬迁、数据完整性、旧分片释放、搬迁后升级 | `testRelocationMigrationAndUpgrade` |
| `OPT_TIME` / `OPT_SPACE` 自动切换与滞回 | `testPolicyAutoSwitch` |
| 两种策略选址差异（CG 局部性 vs 全局最佳拟合，含簇） | `testPolicySelectionStrategies` |
| 连续簇分配、不跨 CG、耗尽 | `testClusterAllocation` |
| 间接块强制整块、禁止碎尾 | `testIndirectBlockForcesWholeBlock` |
| 空间耗尽 `NoSpace` 且状态一致 | `testExhaustion` |
| 失败追加的回滚不泄漏 | `testFailedAppendRollback` |
| 全盘释放后位图 / 直方图零泄漏（24 轮混合负载） | `testRandomizedReleaseZeroLeak` |

另外，独立压力驱动（300 个随机几何 / 操作种子，ASan+UBSan）验证了长序列混合操作下的
不变量与零泄漏；库代码在 `-Wsign-conversion` 下同样干净。

## 不变量校验

`FfsCore::verifyInvariants()` 逐 CG 校验：块位图位与“该块全部分片是否全空”一致；
`histogram[L]` 等于所有块中长度恰为 `L` 的极大空闲运行数。`verifyEmpty()` 进一步要求
所有分片 / 块位图全空且 `histogram[1..fpb-1]` 全零，即题述的“零泄漏”校验。
