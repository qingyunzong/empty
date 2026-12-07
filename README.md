# C++17 嵌入式 RAID10 映射与恢复内核

不依赖外部库的 RAID10 条带映射、降级读、热备重建与在线一致性校验实现。
支持任意成员盘数 `N >= 2`、副本数 `2 <= K <= N` 和可配置的
`chunk_sectors`，覆盖 Linux `md` RAID10 的 `near`、`far`、`offset`
三种几何布局。

## 几何模型

成员盘以 512 字节扇区为单位。给定成员盘容量
`member_sectors`，按 `md` 的取整顺序计算：

```
member_chunks = floor(member_sectors / chunk_sectors)
logical_chunks = floor(floor(member_chunks / far_copies) * N / near_copies)
used_chunks_per_member = ceil(logical_chunks * K / N)
stride_chunks = far_offset ? 1 : floor(used_chunks_per_member / far_copies)
```

布局参数与内核一致：

| layout | near_copies | far_copies | far_offset |
|---|---:|---:|---:|
| `near` | `K` | `1` | false |
| `far` | `1` | `K` | false |
| `offset` | `1` | `K` | true |

逻辑块 `c` 到物理块的换算采用 `md` 的
`__raid10_find_phys()` 公式：

```
stripe = c * near_copies
dev0   = stripe % N
row    = stripe / N
if far_offset: row *= far_copies
```

`near` 副本沿盘号递增并跨盘回卷，`far`/`offset` 副本盘号为
`dev0 + f * near_copies (mod N)`，物理行增加 `f * stride_chunks`。
`far` 将每个成员盘划为 `K` 个大区，`offset` 相邻条带的副本盘号循环
移位一步且距离固定为一个 chunk。整盘集合上的循环盘号回卷使
`N=3`、`K=2` 这类奇数成员盘配置也能保持无碰撞双射。

## 代码结构

- `include/raid10/geometry.hpp`, `src/geometry.cpp`
  - `Geometry::map()` / `map_copy()`：逻辑扇区到全部 `K` 份
    `(disk, physical_sector)`。
  - `Geometry::map_chunk()`：条带映射，供 I/O 与重建使用。
  - `Geometry::inverse()`：物理位置到逻辑扇区的精确反查。
- `include/raid10/volume.hpp`, `src/volume.cpp`
  - 内存成员盘卷、全副本写扇出、按模拟磁头最近距离的降级读。
  - 故障盘、局部坏扇区、热备替换、增量 Recovery、在线 Resync。
- `tests/test_main.cpp`：无第三方测试框架的自检程序。

## 容错与一致性

- 写：向区间内所有在线且未命中坏扇区的副本扇出；只写入部分副本时
  标记为降级，但至少一个健康副本成功才返回成功。
- 读：按 run 粒度跳过离线、未重建或命中坏扇区的副本，在每个健康
  副本中选择磁头绝对距离最近者；同一请求可跨副本拼接坏扇区两侧。
- Recovery：逐逻辑 chunk 扫描，跳过已有效副本，从最近的健康副本
  复制缺失副本。替换盘的全部副本先标记无效。
- Resync：逐 chunk 比较全部可用副本，修复静默不一致并同步无效副本。
  每个 chunk 保存最后一次成功写的 64 位摘要，可识别 `K=2` 时哪一份
  是权威副本；摘要不可用时退化为逐字节多数表决，平票取低 md slot。
- 并发：I/O 与每个维护步骤共用卷锁；chunk 写代数用于确保扫描期间
  的新写不会被旧快照覆盖。测试同时覆盖单线程交错与真实 `std::thread`
  并发。

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build -j
ctest --test-dir build --output-on-failure
```

测试矩阵覆盖 `N=3/4/5`、`K=2/3`、三种布局、跨条带随机读写、
物理/逻辑双向映射双射性、双盘容错边界、局部坏扇区规避、
磁头距离选择、热备重建期并发写以及 Resync 静默不一致修复。
