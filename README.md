# Generational Slab Cache

零外部依赖的 C++17 可嵌入内存键值缓存核心库，实现 Memcached 1.5+ 风格的三段分代 LRU
（`HOT` / `WARM` / `COLD`）、短 TTL 专用 `TEMP` 队列、几何增长 Size Class、固定 1 MiB
Slab Page，以及 Slab Automove 页重平衡。

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

库和测试均启用：

```text
-Wall -Wextra -Wconversion -Werror
```

测试默认执行十万级一次性冷扫描；可用环境变量缩小规模：

```bash
GSB_SLAB_SCAN_COUNT=2000 ./build/test_generational_cache
```

消毒验证已通过：

```bash
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS='-fsanitize=address,undefined -fno-omit-frame-pointer' \
  -DCMAKE_EXE_LINKER_FLAGS='-fsanitize=address,undefined'
cmake --build build-asan -j
./build-asan/test_generational_cache

cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS='-fsanitize=thread -fno-omit-frame-pointer' \
  -DCMAKE_EXE_LINKER_FLAGS='-fsanitize=thread'
cmake --build build-tsan -j
./build-tsan/test_generational_cache
```

## 目录

- `include/gsb/generational_slab_cache.hpp`：公开配置、统计、`ItemRef` 与 `SlabCache` API。
- `src/generational_slab_cache.cpp`：侵入式四链表、Slab 页池、分代状态机和重平衡器。
- `tests/test_generational_cache.cpp`：七个无第三方依赖的场景与并发测试。
- `CMakeLists.txt`：静态库 `gsb_slab_cache` 和 `test_generational_cache`。

## 快速使用

```cpp
#include "gsb/generational_slab_cache.hpp"

using namespace gsb::slab;

CacheConfig config;  // 默认 1 MiB page、1.25 几何增长、20% HOT / 40% WARM
config.max_pages = 32;

SlabCache cache(config);

std::vector<uint8_t> value = {1, 2, 3, 4};
PutStatus status = cache.put("user:42", value, 300'000);  // 300s TTL

if (ItemRef item = cache.get("user:42")) {
    std::vector<uint8_t> copy = item.value();  // 句柄持有引用，可安全离开锁使用
}

RebalanceReport report = cache.rebalance_once();
cache.start_background(20);  // 可选后台周期重平衡
cache.stop_background();
```

TTL 小于 `temp_ttl_threshold_ms`（默认 60000 ms，严格小于）的对象直接进入 `TEMP`
队头，只在 `TEMP` 队列内按 LRU 老化，永不晋升到 `HOT` / `WARM`。

测试时钟可通过 `CacheConfig::clock` 注入，便于确定性验证 TTL、页陈旧度和重平衡。

## 分代状态机

每个 Size Class 独立维护四条侵入式双向链表：

- `HOT`：新的非 `TEMP` 对象插入队头；容量配额为当前 Class 槽位总数的 20%。
- `WARM`：二次命中后仍留在原队列，仅设置 `ITEM_ACTIVE`；HOT 老化时的活跃项晋升到
  `WARM` 队头并清除标记；容量配额为 40%。
- `COLD`：HOT 尾部的未活跃项直接降级到 `COLD` 队头；无独立比例上限，受 Slab 槽位约束。
- `TEMP`：短 TTL 对象专用，不参与晋升。

命中路径不会立即移动链表节点。只有第二次及以后的命中设置 `ITEM_ACTIVE`，因此一次只读
扫描不会把每个扫描项都标记为热数据。HOT 超配额时从队尾老化：

- 带 `ITEM_ACTIVE`：清除标记并晋升 `WARM` 队头。
- 不带标记：直接降级 `COLD` 队头。

`COLD` 尾部因槽位压力被驱逐时：

- 带 `ITEM_ACTIVE`：清除标记并救回 `WARM` 队头。
- 不带标记或已过期：真正从索引、链表和 Slab 槽位中移除。

`WARM` 超过 40% 配额时，其最老尾部降级到 `COLD`，保留后续二次命中标记，由 COLD 驱逐
规则继续裁决。

## Slab 页与 Automove

- Slab Page 固定为 1 MiB；Size Class 槽位大小按 `growth_numerator / growth_denominator`
  几何增长，默认 `5 / 4 = 1.25`。测试可设为 `2 / 1` 以获得确定性的 64、128、256……
- 每页划分为定长槽位，`PagePool` 管理已分配页和全局空闲页；页 ID 在 reformat 后保持不变。
- 当饥饿 Class 累积到配置阈值的非过期驱逐，且另一个 Class 存在高过期率、高陈旧率或长期
  未触及页时，重平衡器按过期数、陈旧数和可回收比例选择最佳捐赠页。
- 迁移时先把页从捐赠 Class 摘除，再遍历全部槽位：
  - 无外部 `ItemRef` 的过期/低热度项直接驱逐并释放槽位。
  - 被外部读者持有的项由 intrusive 引用计数保活；缓存释放自己的引用后，`ItemRef`
    仍可安全读取值，最后一个句柄释放时对象自销毁。
  - 所有槽位指针清空、空闲索引归还后，整页回到全局页池，并按饥饿 Class 的槽位大小
    `reformat` 后挂载到目标 Class。

`ItemRef` 是移动友好的强引用句柄；`SlabCache` 的公开方法由内部互斥锁保护，句柄本身
不依赖缓存锁，可在缓存后续驱逐、页迁移甚至缓存销毁后继续持有未释放的对象。

## 测试覆盖

- `basic-generations-ttl`：`TEMP` 旁路、TTL 过期、第二次命中才置位且不移动队列。
- `hot-aging-cold-rescue`：HOT 活跃项晋升 WARM、一次性冷项降级 COLD、COLD 活跃项救回。
- `large-cold-scan-warm-isolation`：十万级唯一冷扫描后，8 个 WARM 热键仍全部位于
  `WARM`，扫描项不进入 `WARM`，且无误驱逐。
- `one-mib-page-migration`：旧 1024 字节 Class 占满 1 MiB 页并陈旧，工作负载切换到
  2048 字节 Class 并制造非过期驱逐后，同一页安全迁移并按新 Class 重新格式化。
- `active-reference-no-dangling`：迁移页中持有两个 `ItemRef`，迁移和大量槽位复用后
  句柄值仍正确，复制/释放引用计数行为正确。
- `background-rebalancer`：后台线程按注入时钟完成同一迁移。
- `concurrent-read-write`：8 个线程混合读写 128 个键，ThreadSanitizer 下无竞争。
