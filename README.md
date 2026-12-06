新一代写时复制文件系统 Bcachefs 采用统一变长键值结构 `bkey` 表示文件数据区段（Extent），其键按结束位置 `(inode, offset_end, snapshot)` 排序而非起始位置，从而在插入新覆盖区段时能通过单次前向扫描处理前截断、后截断、中间切分与完全覆盖；同时为避免每次更新都重写 B-Tree 节点，变更先追加写入带单调 `journal_seq` 的日志桶，在恢复时按序号重放并与树上现有 `bkey` 合并。请为本地文件系统核心层实现一套可嵌入的 C++17 `bkey` 区间 B-Tree 与日志重放组件（仅依赖 C++ 标准库，开启 `-Wall -Wextra -Wconversion -Werror`）。需要完成：1）实现以 `(inode, offset_end, snapshot)` 为序的区间 `bkey` 树，支持区段插入时的全部 5 种覆盖情形（完全覆盖旧键、裁切旧键左端、裁切旧键右端、将旧键从中间劈裂为左右两段、以及写入 `WHITEOUT` 墓碑打洞），并在物理地址与快照号连续时执行相邻区段自动合并；2）维护带 `journal_seq` 与 CRC 校验的环形日志记录流：支持将多笔 `bkey` 事务打包写入日志条目，记录每个 B-Tree 节点的 `last_journal_seq` 水位线；崩溃恢复时仅重放 `entry.journal_seq > node.last_journal_seq` 的条目，确保幂等重放不会覆盖更新版本或遗漏未刷盘变更；3）支持快照层级可见性读：按快照祖先链由子向父解析任意 `[lo, hi)` 逻辑区间，拼接多代快照的有效数据切片并正确屏蔽子快照的 `WHITEOUT`。测试需覆盖同一偏移跨多代快照覆盖/打洞、日志半写截断恢复、以及随机顺序落盘部分节点后的幂等重放校验。

## 实现总览

仅依赖 C++17 标准库，CMake 构建默认开启
`-Wall -Wextra -Wconversion -Werror`（另以 `-Wpedantic -Wshadow
-Wold-style-cast -Wsign-conversion` 验证零警告）。

| 模块 | 头文件 | 实现 | 职责 |
| --- | --- | --- | --- |
| 统一键/变更 | `include/bcfs/bkey.h` | — | `Key(inode, offset_end, snapshot)`、`BKey`、`Mutation` |
| 区间 B+Tree | `include/bcfs/btree.h` | `src/btree.cpp` | 叶链表、单次前向扫描、五种覆盖、相邻合并、节点水位线、分裂、刷盘 |
| 节点镜像存储 | `include/bcfs/node_store.h` | `src/node_store.cpp` | CRC 自描述节点镜像、崩溃丢节点/坏镜像模拟 |
| 环形日志 | `include/bcfs/journal.h` | `src/journal.cpp` | 打包事务、单调 `journal_seq`、CRC、回绕、半写检测 |
| 快照可见性 | `include/bcfs/snapshot.h` | `src/snapshot.cpp` | 祖先链由子向父拼接 `[lo,hi)`、`WHITEOUT` 屏蔽父代 |
| 门面/恢复 | `include/bcfs/extent_fs.h` | `src/extent_fs.cpp` | WAL-first 写入、checkpoint、幂等重放驱动 |
| CRC32 | `include/bcfs/crc32.h` | `src/crc32.cpp` | IEEE 802.3 CRC（编译期常量表） |

### 区间插入的五种情形

`BTree::build_interval_mutations` 对单次前向扫描得到的每个重叠旧键，按
`keep_left = old.start < lo` 与 `keep_right = old.end > hi` 归类：

1. 两者皆 false：新键完全覆盖，删除旧键；
2. 仅 keep_left：右端裁切，旧键收缩为 `[old.start, lo)`；
3. 仅 keep_right：左端裁切，旧键平移为 `[hi, old.end)`（物理地址同步偏移）；
4. 两者皆 true：中间劈裂，生成左右两个幸存段；
5. 追加新 `BKey`，`WHITEOUT` 时即为墓碑。

整个截断 + 相邻合并在 `prepare_interval_write` 中折叠为**一个日志事务**，
先写 WAL 再 `apply`，保证事务原子性与重放一致性。相邻合并要求同
`(inode, snapshot)`、同类型、逻辑相邻；数据段还要求物理地址连续，
`WHITEOUT` 相邻即合并。

### 日志与恢复的幂等性

- 每个节点维护 `last_journal_seq`；`apply` 对
  `leaf.last_journal_seq >= entry.seq` 的变更直接计入水位线跳过；
- 键级版本守卫：同键 upsert/delete 在 `entry.seq < existing.journal_seq`
  时拒绝，任何重放顺序都不会回滚更新版本；
- 环形日志条目带 magic + 长度 + CRC 尾部，扫描器对回绕处的半写/陈旧槽位
  容错跳过，并只保留从最新条目可达的连续 seq 后缀；
- `recover()` 从持久化根（根镜像丢失时从空树）重放全部有效条目，重复
  重放第二次的 `mutations_applied` 必为 0。

### 快照读

`SnapshotResolver::ancestry_chain` 由请求快照沿父指针上行；`read_range`
在每个逻辑位置优先取最年轻的覆盖区段，遇新生代空洞时回退父代，遇
`WHITEOUT` 立即作为硬屏障终止祖先查找，并在新生代区段重新开始处截断
祖先切片。

## 构建与测试

```sh
cmake -S . -B build
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/bcfs_tests            # 直接运行 21 个用例，可传名称子串过滤
```

测试覆盖：五种覆盖与自动合并、叶分裂与水位线、日志打包/CRC/半写截断/
回绕回收、多代快照拼接与打洞屏蔽、崩溃后部分节点丢失的随机重放（含双重
幂等重放）、小环多次回绕恢复，以及 4 组种子 × 1500 次随机操作对照独立
区间参考模型的压力测试。
