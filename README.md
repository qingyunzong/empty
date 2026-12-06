# MGA TIP / Delta Backversion / Waterline GC

一个可嵌入的 C++17 多代架构（MGA）存储内核，仅依赖标准库。它实现：

- 每事务严格 2 比特的 `TIP` 分页事务状态位图；
- `OAT`、`OIT`、`OST` 三水位线的实时推进；
- 记录头版本链与只保存旧字节差异的 Delta Backversion；
- `Snapshot` 与 `ReadCommitted` 两类读取视图；
- 读线程协同 GC、全局 Sweep 与可选后台 GC 线程；
- 两阶段提交的 `Limbo` 状态、崩溃恢复 `Dead` 标和回滚清理。

## 目录

- `include/mga/tip.hpp`：`TIPPage`、`TIPManager`、`Snapshot`、`ReadCommittedView`
- `include/mga/delta.hpp`：Delta 编解码与 `DeltaPatch`
- `include/mga/version_chain.hpp`：版本链、历史读取与单记录 GC
- `include/mga/engine.hpp`：带事务目录、记录目录和混合 GC 的嵌入式引擎
- `include/mga/mga.hpp`：聚合头文件
- `tests/mga_tests.cpp`：协议与场景测试

## TIP 与水位线

每个事务占 2 比特，编码为：

| 值 | 状态 |
|---|---|
| `00` | `Active` |
| `01` | `Limbo` |
| `10` | `Dead` |
| `11` | `Committed` |

默认每页 16,384 个事务（4,096 字节位图），也可指定任意非零事务容量。事务 ID 从 1 单调分配，页与槽位由 ID 直接计算。

`TIPManager` 同时维护三个实时水位线：

- `OAT`：最老 `Active` 事务；没有活跃事务时为 `nextTransaction`。
- `OIT`：最老非 `Committed` 事务（含 `Active`、`Limbo`、未清扫的 `Dead`）。
- `OST`：最老持有快照的事务；没有快照时为 `nextTransaction`。

事务进入 `Limbo` 不改变 `OIT`；提交或崩溃回滚分别转为 `Committed`/`Dead`。全局 GC 确认所有 `Dead` 版本已从记录链移除后，调用 `markDeadCleaned`，此时清扫后的 `Dead` 不再钉住 `OIT`，`OIT` 立即推进并可触发下一轮 Sweep 统计。

快照事务会捕获创建瞬间的可见上界与当时所有非 Committed 事务集合。因此：

- 快照创建后提交的事务不会出现在旧快照中；
- 创建时仍为 `Active`/`Limbo`、后来提交的事务也不会出现在旧快照中；
- 快照事务可看见自己的未提交修改；
- `ReadCommitted` 每次读取都查询当前 `Committed` 状态。

## 版本链与 Delta

记录链的最新代保存完整 payload；每个更老代只保存指向其直接后继新代的 `DeltaPatch`。补丁 Token 只有两种：

- `CopyNewer(offset, length)`：从新代复制未变化字节；
- `LiteralOlder(length, bytes)`：仅保存旧代发生变化区间的原始字节。

相同长度更新会按连续字节差异分组成多个 Copy/Literal 段；长度变化时采用公共前后缀加旧中间区段。补丁不保存新代原始字节，读取时从链头开始沿 Delta 逆向逐步应用，直到找到当前视图可见的版本。

## GC 语义

每次读取默认触发一次协同 GC，也可关闭后手动执行：

1. 对每个活跃稳定快照，在主链上定位其实际可见版本；
2. 保护所有快照的可见版本以及最新 `Committed` 版本；
3. 清除不属于任何受保护路径的旧尾部；
4. 无条件剔除 `Dead` 事务版本，并重编码邻近 Delta 以保持剩余链可读；
5. 所有记录扫描完毕后，将所有已无残留版本的 `Dead` 事务标记为已清扫，推进 `OIT`。

所以长快照事务只要仍存活，其可见的旧代及其重建路径不会被裁掉；快照结束后的下一次 GC 可立即把完整历史压缩回最新可见代。`Dead` 回滚版本即使位于链头，也会被删除并由更老版本重新成为链头。

后台线程可通过 `startBackgroundCollection(interval)` 启动，`stopBackgroundCollection()` 或引擎析构会可靠 join。

## 基本用法

```cpp
#include "mga/engine.hpp"

mga::Engine db;

auto writer = db.beginTransaction();
auto record = db.createRecord(writer, std::vector<std::uint8_t>(128, 0));
db.commitTransaction(writer);

auto reader = db.beginTransaction(mga::IsolationLevel::Snapshot); // 钉住 OST
auto old = db.readRecord(record, reader);

writer = db.beginTransaction(mga::IsolationLevel::ReadCommitted);
auto bytes = old.value();
bytes[9] = 0xAA;
db.updateRecord(record, writer, bytes);
db.prepareTransaction(writer); // Active -> Limbo
db.commitTransaction(writer);  // 二阶段决议提交

auto sameOld = db.readRecord(record, reader); // 仍看到快照时刻内容
db.commitTransaction(reader);

auto finalWriter = db.beginTransaction(mga::IsolationLevel::ReadCommitted);
auto current = db.readRecord(record, finalWriter); // 看到提交后的新内容
db.commitTransaction(finalWriter);
```

崩溃恢复路径：

```cpp
db.markTransactionDead(tx); // 模拟未决 Limbo 在重启后被判定回滚
auto stats = db.recoverCrashedTransactions();
```

## 构建与测试

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j
ctest --test-dir build --output-on-failure
```

库与测试均以 `-Wall -Wextra -Wconversion -Werror` 编译。测试覆盖：

- 2-bit 位图字节布局、跨 TIP 页分配、`Limbo`/`Dead` 转换与三水位线推进；
- Delta 相同长度部分更新、扩长、缩短、全空与损坏输入；
- 连续 50 次单字段更新，50 个历史快照由多线程并发读取并逐字节校验；
- 长快照钉住旧代，GC 期间版本数不下降；快照结束后立即回收到单代；
- 两阶段 `Limbo` 可见性、快照隔离、`Dead` 回滚/崩溃清除，以及夹在有效版本中间的 `Dead` 差分链拼接；
- 协同读 GC 与后台 GC 线程生命周期。
