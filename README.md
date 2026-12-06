# HyperClockCache

一个可嵌入的 C++17 Header-only 并发块缓存库，实现固定容量开放定址、线性探测、
64 位打包时钟元数据、无表锁 `Lookup`、自适应 Clock 淘汰、同键插入去重和严格容量控制。

头文件：`include/hyper_clock_cache/hyper_clock_cache.hpp`
测试：`tests/test_hyper_clock_cache.cpp`

## 快速使用

```cpp
#include "hyper_clock_cache/hyper_clock_cache.hpp"

struct Block { /* 数据库块及其析构逻辑 */ };

hcc::CacheOptions<uint64_t, std::shared_ptr<Block>> options;
options.capacity_bytes = 64ull * 1024 * 1024;
options.table_slots = 4096;          // 内部向上取到 2 的幂
options.max_load_percent = 80;
options.strict_capacity_limit = false;
options.hit_saturation = 8;
options.on_evict = [](uint64_t key,
                      const std::shared_ptr<Block>& block,
                      std::size_t charge) {
    // 条目经过 EBR 宽限后回收时调用；block 仍在回调期间有效。
};

hcc::HyperClockCache<uint64_t, std::shared_ptr<Block>> cache(options);

auto inserted = cache.Insert(/*key=*/1, std::make_shared<Block>(),
                            /*charge=*/4096);
inserted.handle.Release();           // Insert 返回的句柄也持有一次钉住引用

if (auto handle = cache.Lookup(1); handle.has_value()) {
    const std::shared_ptr<Block>& block = handle->value();
    // 读取块；handle 有效期间，Clock 淘汰不会移走该条目。
    cache.Release(*handle);           // 也可以调用 handle->Release()
}
```

`Value` 可以是任意可移动类型；若希望精确跟踪块生命周期，使用
`std::shared_ptr<Block>` 并在 `Block` 析构函数中维护存活计数。

## 64 位元数据布局

每个槽位包含一个原子 `uint64_t meta`、一个原子发布的不可变 `Entry*`
和一个由结构临界区管理的 `shared_ptr<Entry>` 所有权。元数据打包如下：

| 位段 | 宽度 | 字段 |
| --- | ---: | --- |
| 0..1 | 2 | `state`：`EMPTY` / `UNDER_CONSTRUCTION` / `OCCUPIED` / `EVICTED` |
| 2..23 | 22 | `refcount`：外部 `Handle` 钉住数 |
| 24..33 | 10 | `hit_counter`：饱和时钟命中计数 |
| 34..63 | 30 | `displacement`：相对哈希 home 的线性探测距离 |

`hcc::ClockMeta::Pack` / `Decode` 提供无魔法数的编解码；测试包含最大位段往返检查。

## 并发与淘汰协议

- `Lookup(key)` 不获取缓存表互斥锁。它进入线程本地 EBR 读纪元后扫描槽位，
  加载原子发布的 `Entry*`，比较不可变 key；命中时用单次 CAS 同时完成
  `refcount + 1` 和饱和 `hit_counter + 1`。
- `Handle` 是 move-only 句柄。`Release` 用 CAS 递减打包引用；引用归零后，
  普通条目仍由槽位持有，直到 Clock 淘汰；若条目已被显式 `Erase` 标记为
  `EVICTED` 僵尸，则最后一个句柄释放时归还容量计费、触发驱逐回调，并把条目
  转入 EBR 退役列表安全回收。
- Clock 手用 `std::atomic<size_t>::fetch_sub` 循环递减并按槽数取模。扫描到
  `refcount == 0 && hit_counter > 0` 时 CAS 递减命中计数，给予第二次机会；
  扫描到 `refcount == 0 && hit_counter == 0` 时 CAS 置为 `EVICTED`，
  解除发布并将 `Entry` 放入 EBR 退役列表。
- 删除采用墓碑（`EVICTED`）而非清空中间槽，因此后续线性探测键不会因删除而
  失去可达性。插入扫描会复用第一个 `refcount == 0` 的墓碑；`DebugVerify()`
  会检查每个存活键的 displacement 元数据和从 home 开始的探测可达性。
- 插入/结构修改由 `mutation_mutex_` 串行化，以保证开放定址扫描、同键去重和
  墓碑复用的简单性；读路径和元数据 CAS 不依赖该锁。
- `Insert` 在容量超限或存活槽负载达到阈值时触发自适应 Clock 扫描。
  `strict_capacity_limit=true` 且淘汰后仍无法满足 `charge` 时返回
  `InsertStatus::kCapacityExceeded`，不会分配新条目；所有条目均被外部句柄
  钉住时会明确拒收，而不是耗尽槽位或内存。
- EBR 退役回收会检查所有已注册读线程的纪元；仍可能被旧 `Lookup` 访问的
  `Entry` 保留在退役列表，下一次插入、`Erase` 或 `Drain()` 时再回收。

## 构建与测试

要求 CMake ≥ 3.16 和支持 C++17 的编译器。

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j
ctest --test-dir build --output-on-failure
```

测试目标对库头文件和测试代码启用：
`-Wall -Wextra -Wconversion -Werror -Wpedantic`。

压测参数可通过环境变量调整：

```bash
HCC_STRESS_SECONDS=5 HCC_THREADS=16 HCC_KEYS=128 \
  ./build/hyper_clock_cache_tests
```

测试覆盖：

- 元数据位段打包/解码和饱和边界；
- 基本命中、未命中、句柄释放、同键插入去重；
- 僵尸条目在最后 `Release` 时触发回调并归还计费；
- Clock 第二次机会、淘汰计数、displacement 与探测链完整性；
- 被句柄钉住的条目不会被 Clock 淘汰；
- `strict_capacity_limit` 下 10 个条目全部外部钉住时第 11 个插入被拒收；
- 8/16 线程混合 Lookup、Insert、Erase、Drain 和 Clock 淘汰压测，结束后校验
  `DebugVerify()`、当前键公共 `Lookup`、未释放句柄数、块存活数和创建/析构计数。

## 已执行的验证

- GCC 15.2，C++17，严格警告构建通过。
- 普通重复运行 `hyper_clock_cache_tests` 多轮全部通过。
- ThreadSanitizer 构建下运行 8/16 线程压测，未报告数据竞争。
- AddressSanitizer + UndefinedBehaviorSanitizer 构建下运行高并发压测，
  未报告内存错误或未定义行为；LeakSanitizer 在当前受限沙箱的 ptrace 环境中
  无法初始化，因此泄漏闭合由测试内 `BlockTracker` 的 live/created/destroyed
  计数和缓存句柄计数显式验证。
