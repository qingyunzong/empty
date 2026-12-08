# ttlstore

可嵌入的 C++20 日志型 TTL 存储组件。它把前台写入缓冲、时间窗分段归并、热冷原子切换、整段过期淘汰和崩溃恢复放在同一个元数据快照协议下，重点解决三类并发错误：

- 同键续期写入被较旧的归并输出覆盖；
- 过期的新版本被整段丢弃后，旧版本突然重新可见；
- 范围扫描跨越迁移/归并边界时出现重复、遗漏或半旧半新的结果。

## 核心模型

```text
                原子发布 (shared_ptr<const Snapshot>)
                             |
   +-------------+    +------+------+    +-------------+
   | Hot segments|    | Cold segments|   | Tombstones  |
   +------+------+    +------+------+    +------+------+
          \                 |                  /
           \------ 每个段精确维护 -------------/
                  min/max timestamp
                  min/max sequence
                  min/max expire
                  entry count

   active buffer: 只由写锁修改；读侧在 shared_lock 下取一致前缀
```

- 每个 `Entry` 带单调递增的逻辑序号 `seq`、事件时间 `timestamp` 和绝对过期时间 `expire_at`。
- 读取按 `seq` 选择最新版本。归并只搬运不可变段，新写入进入活动段，因此新写入不会被旧归并结果压回。
- `get` 先找到最大 `seq` 的版本（包括已过期版本），再判断过期；这保证“新版本已过期”不会退化为读取旧版本。
- 整段淘汰把一个段移入 tombstone 集；墓碑以该段的最大 `seq` 遮蔽更旧版本；只有当所有存活段的时间序号都严格大于墓碑上界时才裁剪墓碑。
- 归并、热冷迁移和整段淘汰都通过一次 `Snapshot` 指针交换提交；在途读者持有旧快照及其 `shared_ptr<SegmentData>`，不会被回收。

## 关键接口

```cpp
#include "ttlstore/store.hpp"

ttlstore::Options options;
options.active_segment_max_entries = 4096;
options.merge_window_ns = 30'000'000'000LL;
options.directory = "/data/index";      // 可选：开启清单 + 段文件 + WAL
options.sync_writes = true;             // 可选：逐条 WAL fsync

ttlstore::Store store(options);

store.put("user:42", "{\"name\":\"A\"}", std::chrono::minutes(10));
store.put_until("user:42", "{\"name\":\"B\"}", expire_at_ns); // 同键续期

auto value = store.get("user:42");
auto page  = store.scan({.lower_key = "user:40", .upper_key = "user:50"});

store.purge_expired(now_ns);        // 整段过期淘汰
store.migrate_cold(now_ns);         // 热层 -> 冷层原子重分类
store.merge_segments(false);        // 时间窗归并（乐观构建，原子提交）
store.maintain(now_ns);             // purge + migrate + merge
store.flush();                      // 活动段封存并推进 WAL checkpoint

auto manifest = store.snapshot();   // 读取当前元数据快照
```

`snapshot()` 暴露每个段的 `SegmentInfo`，包括类别、状态、是否落盘，以及精确的
`min_timestamp / max_timestamp / min_seq / max_seq / min_expire / max_expire / entry_count`。

## 并发与可见性规则

1. **写入**：写入锁内分配 `seq`，先追加 WAL（可选 fsync），再加入活动段；达到阈值后封存为不可变段并发布新快照。
2. **读取**：在 `shared_lock` 下取得当前快照与活动段一致前缀，再在锁外扫描不可变段。
3. **归并**：只在锁外构建输出；提交时校验基础快照未被封段/淘汰改变，否则丢弃半成品并在下一轮重试。
4. **淘汰**：一次快照交换把候选段移入 tombstone；旧快照可继续服务在途读者。
5. **回收**：段内存和已解引用文件默认延迟回收，使百万段/百万键的淘汰本身保持 O(段数)；后台回收线程最终释放。

## 持久化与崩溃恢复

目录布局：

```text
data/
  manifest.dat         原子提交的元数据快照
  wal.log              前台写入日志
  seg-<id>.dat         已提交段
  *.tmp                半途产物（重启时清理）
```

提交顺序：

1. 段文件写入 `seg-<id>.tmp`，fsync，rename 为 `seg-<id>.dat`；
2. `manifest.dat` 写入临时文件，fsync，rename，fsync 目录；
3. 发布内存快照；
4. WAL checkpoint（封段时）或删除被替换段文件。

重启时以 `manifest.dat` 为唯一真相：

- 加载被引用的段并重新核算统计，校验 id、CRC 和元数据；
- 回放 `seq > checkpoint` 的完整 WAL 记录（CRC 失败或尾部截断则从最后有效记录截断）；
- 删除所有 `*.tmp` 和未被清单引用的 `seg-*.dat`；
- 重复启动执行相同步骤，因此清理幂等。

因此“已 rename 但未入清单”“已入清单但旧段未删除”两类半途状态都能恢复到一致状态。

## 构建、测试与基准

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/ttlstore_bench --entries 1000000 --max-purge-ms 50
```

测试覆盖：

- 段最小/最大时间戳与序号区间的精确性；
- 同键续期、跨段可见性、过期新版本遮蔽旧版本；
- 热冷迁移期间并发范围扫描；
- 4 写线程 + 3 读线程 + 维护线程的混合压测；
- 续期写与并发淘汰；
- 持久化重开、WAL 重放、墓碑持久化；
- fork 子进程在封段/归并/淘汰多个阶段 `_exit` 的真实崩溃注入；
- 孤儿 `*.tmp` / 未引用段文件的幂等清理。

本机（C++20，100 万条过期 entry）实测：

```text
segments_before=244 active_before=1
removed_segments=245 removed_entries=1000000 pruned_tombstones=245
purge_ms≈0.05
reclaim_ms≈12–24
```

淘汰的元数据切换在微秒级完成；包含实际释放 100 万条字符串内存的回收也低于 50ms。

## 可调参数与说明

- `active_segment_max_entries`：活动段封存阈值。
- `merge_window_ns`：相邻段可合并的最大时间跨度。
- `max_merge_entries`：单个归并输出的条目上限。
- `cold_after_ns`：`max_timestamp <= now - cold_after_ns` 的段迁移到冷层。
- `directory`：为空时纯内存运行；设置后开启清单/WAL/段文件。
- `sync_writes`：逐条 WAL 与元数据 fsync，适合崩溃一致性优先场景。
- `maintenance_interval`：可选周期维护线程；为零时由调用方显式驱动 `maintain()`。

同一目录应由单个 `Store` 实例独占打开。
