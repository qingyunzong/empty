# APFS 风格 COW 容器核心库

零外部依赖的 C++17 可嵌入核心库，实现 APFS 风格的对象映射表（OMAP）、
卷级物理配额、共享容器空间仲裁、快照代际回收，以及 Spaceman 空闲队列与
检查点恢复。公共入口为 `include/cowfs/omap_spaceman.hpp`。

## 构建与测试

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON
cmake --build build
ctest --test-dir build --output-on-failure
```

库和测试均使用 C++17，并以
`-Wall -Wextra -Wconversion -Werror`（GCC/Clang）编译。测试覆盖配额保底、
预约借用、硬配额拦截、多快照交错覆盖、墓碑可见性、Spaceman 水位延迟合并、
检查点校验和与崩溃重启空间守恒。

## 组件

- `OmapIndex`：双键 `(oid, xid)` 有序版本映射。插入新版本不会覆盖旧版本；
  `lookup(oid, snap_xid)` 通过 `upper_bound` 返回 `xid <= snap_xid` 的最新
  未回收版本。墓碑和已回收版本返回空。
- `Spaceman`：容器级区间分配器。释放范围先进入按 `(xid, paddr, blocks)`
  排序的 pending（Internal Pool）队列；仅当
  `min_live_xid > release_xid` 时才合入主空闲区间。pending 区间绝不参与分配。
- `CowContainer`：组合每卷 OMAP、快照集合、卷级计数器和共享 Spaceman，
  负责写入、删除、快照删除、精确回收、配额仲裁及检查点。

## 基本用法

```cpp
#include "cowfs/omap_spaceman.hpp"

cowfs::CowContainer container(/*blocks=*/128, /*block_size=*/4096);
container.add_volume("vol-a", /*reserve_blocks=*/16, /*quota_blocks=*/64);
container.add_volume("vol-b", /*reserve_blocks=*/16, /*quota_blocks=*/64);

cowfs::PhysicalRange version1;
container.write_object("vol-a", /*oid=*/7, /*xid=*/1, 4, &version1);
container.create_snapshot("vol-a", 1);

cowfs::PhysicalRange version2;
container.write_object("vol-a", /*oid=*/7, /*xid=*/2, 4, &version2);

// 快照 1 仍引用 version1，因此此时不会进入 Spaceman 回收队列。
cowfs::PhysicalRange visible = *container.lookup("vol-a", 7, 1);

container.delete_snapshot("vol-a", 1);
// version1 已不可见，按 release_xid=2 挂入 pending 队列。
```

## 空间语义

### 配额与预留

`reserve_blocks` 是卷的保底容量，`quota_blocks` 是硬上限。所有卷的 reserve
总和不得超过容器总块数。对卷 `i` 的实时可分配上界为：

```text
min(quota_i - used_i, free - sum(max(0, reserve_j - used_j)), j != i)
```

即本卷可以先消耗自己的未用预留，再借用容器中没有被其他卷保底预留的空闲
空间。其他卷尚未使用的 reserve 不会被本卷透支。物理分配失败返回
`reserve_borrow_denied`；越过 quota 返回 `quota_exceeded`。
`add_volume_bytes()` 按块大小把 reserve 向上取整、quota 向下取整，以保证
字节级硬上限不会被块粒度放大。

卷的 `used_blocks` 按“当前仍被活跃版本占用的物理块”实时扣减。版本一旦
被 OMAP 判定为不可见并移交给 Spaceman，就立即释放卷配额；对应物理块在
安全水位推进前仍位于 pending 队列，不能分配。

### 精确快照回收

快照必须创建在卷的 `current_xid`。写覆盖或墓碑在 `xid_2` 发生后，
`CowContainer` 会重新计算每个对象的可见版本：任一存活快照、活跃 reader
或当前状态所看到的版本均保留，其余旧版本进入回收。因此旧版本 `xid_1`
只在 `[xid_1, xid_2)` 内没有存活快照时才会释放，等价于精确的区间判定。
删除快照会重新扫描该卷全部 OMAP 历史，回收所有已夹在相邻快照之间、不再
可见的死块。

墓碑只占用逻辑历史，不占物理块；删除对象后的查询不会回退到更旧版本。

### 代际空闲队列与水位

释放块先写入 pending 队列，记录 `(release_xid, paddr, length)`。同一次释放
且在相同 `release_xid` 下的相邻区间会被合并。`min_live_xid` 由所有卷的
当前 xid、存活快照和显式 reader 的最小值决定。安全条件使用严格大于：

```text
release_xid < min_live_xid
```

满足后才合入主空闲区间并允许新分配。这样即使释放发生在当前事务，也必须
等水位真正越过该事务 xid 才能复用。

### 检查点

`CowContainer::checkpoint()` 生成带版本号、magic 和双层 FNV-1a 校验和的
二进制状态，包含 OMAP 历史、快照、卷配额计数、Spaceman 主空闲区间、
pending 代际队列、水位与 reader。`restore()` 严格验证校验和、区间划分、
计数守恒、可见版本未回收以及体积/配额关系。

`save_checkpoint_file()` 先写同目录 `.tmp` 文件再原子 `rename`，避免覆盖
过程中留下半个检查点；`load_checkpoint_file()` 读取并恢复。恢复后的
`verify_space_conservation()` 应始终满足：

```text
free_blocks + pending_blocks + sum(volume.used_blocks) == total_blocks
```

该库不内置锁；嵌入多线程运行时应由调用方串行化写操作，或在外层加锁。

## 测试入口

`tests/test_omap_spaceman.cpp` 包含固定场景、确定性随机压力循环和每 100
步的检查点往返恢复；`CowContainer::verify_space_conservation()` 在随机
循环中持续验证所有空间、OMAP、快照和回收不变量。
