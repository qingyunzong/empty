# cheney_gc — C++17 分代 Cheney 半空间复制 GC + 记忆集

面向高吞吐对象分配的托管运行时内存子系统库。纯 C++17 标准库实现，单头文件、
可直接嵌入，严格通过 `-Wall -Wextra -Wconversion -Werror -Wpedantic`。

## 核心机制

- **新生代双半空间**：两个等大的连续字节缓冲区 `FromSpace` / `ToSpace`，
  碰撞指针（bump-pointer）分配；每次 Minor GC 翻转角色。
- **Cheney 广度优先复制扫描**：`scan` / `free` 双指针驱动，显式工作队列
  （另加一条晋升对象扫描队列），全程零递归栈；存活对象紧致复制到 `ToSpace`。
- **原地 Forwarding Pointer**：复制后在原对象 `GcHeader::forward` 字写入新地址，
  共享（菱形）与双向环/自环引用通过转发链保持拓扑与地址一致性。
- **年龄与晋升**：对象每熬过一次 Minor GC `age + 1`；达到
  `tenuring_threshold` 晋升老年代；`ToSpace` 预算不足时触发
  **Premature Promotion**（`Config::cheney_to_evacuation_bytes` 可限定
  Cheney 复制预算，默认 0 表示使用整个半空间）。
- **根集 + Remembered Set 驱动的快速 Minor GC**：只扫描注册根槽、记忆集槽位
  以及本次被复制/晋升的对象；不扫描无关老年代对象（测试用扫描计数精确验证）。
- **跨代写屏障与记忆集去重**：`writeField` / `writeBarrier` 在老年代对象写入
  新生代指针时登记**源槽位地址**（`unordered_set<Word>` 天然去重）；Minor GC
  后槽位更新为转发地址，目标全部晋升老年代或不再位于新生代时自动剔除该条目；
  晋升对象扫描时新产生的老→新边会即时登记。
- **全堆 Major GC**：先做 Minor scavenge，再对老年代做迭代式 mark（显式栈 +
  位图，可穿越新生代发现 young→old 边）与 mark-compact；重写所有根槽、老年代
  与新生代对象中的旧指针，复制紧致后从存活图重建 Remembered Set。老年代 bump
  分配失败会自动触发 Major 并重试。
- 槽位读写统一走 `std::memcpy`，不依赖 strict-aliasing 放宽。

## 目录

```
include/cheney_gc.hpp      # 单头库（命名空间 cheney_gc）
tests/test_gc.cpp          # 9 组功能/回归测试，9300+ 项 CHECK
tests/stress_gc.cpp        # 240 轮确定性随机图模糊/不变量压力测试
examples/basic_usage.cpp   # 可嵌入用法示例
CMakeLists.txt             # INTERFACE 库 + gc_tests / gc_stress / gc_example + ctest
```

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j
ctest --test-dir build --output-on-failure

# 或直接用要求的严格标志编译
g++ -std=c++17 -Wall -Wextra -Wconversion -Werror -Wpedantic \
    -Iinclude tests/test_gc.cpp -o gc_tests && ./gc_tests
g++ -std=c++17 -O2 -Wall -Wextra -Wconversion -Werror -Wpedantic \
    -Iinclude tests/stress_gc.cpp -o gc_stress && ./gc_stress
```

已验证：Debug 严格构建零警告；`-O2` 严格编译通过；`gc_tests` 与 `gc_stress`
在 ASan+UBSan 下多轮运行无报告；重复运行结果稳定。

## 快速上手

```cpp
#include "cheney_gc.hpp"
using namespace cheney_gc;

struct Node {
    GcHeader gc;          // 必须是第一个成员
    Node* left;
    Node* right;
    int id;
};

void scanNode(void* obj, SlotVisitor& v) {
    Node* n = static_cast<Node*>(obj);
    v.visit(reinterpret_cast<Word*>(&n->left));
    v.visit(reinterpret_cast<Word*>(&n->right));
}

Config cfg;
cfg.young_semispace_bytes = 64 * 1024; // 每个半空间 64 KiB
cfg.old_bytes             = 256 * 1024;
cfg.tenuring_threshold    = 2;

GcHeap heap(cfg, &scanNode);

Node* root = heap.allocate<Node>();   // 新生代 bump 分配
heap.addRoot(root);                   // 注册根变量（GC 会更新它）

Node* child = heap.allocate<Node>();
root->left = child;                   // 年轻→年轻可直接写

Node* oldNode = heap.allocateOld<Node>();
heap.addRoot(oldNode);
heap.writeField(oldNode, oldNode->left, child); // 老→新必须走屏障

heap.minorCollect();                  // 快速新生代回收
heap.majorCollect();                  // 全堆（老年代 mark-compact）
```

约定：

- 每个托管对象首成员必须是 `GcHeader`；`allocate<T>()` 传入的 `sizeof(T)`
  包含头部，对象按 `sizeof(Word)` 对齐取整（目标平台指针宽度）。
- `ScanFunction` 必须枚举对象内所有 GC 指针槽；回调内不得分配对象或触发 GC。
- 根变量用 `addRoot(T*&)` 注册其地址；GC 移动对象后会原地更新该变量。
- 任何老年代对象 → 新生代对象的指针写入都必须经过 `writeField`/`writeBarrier`。
- 收集为 stop-the-world、单线程使用；库本身不提供线程同步。

## 测试与需求对应

- `test_diamond_cycle_topology`：菱形共享 + 双向环 + 自环，跨 8 轮 Minor GC
  逐轮校验边地址、共享同一性、当前代地址有效性，并校验首次 GC 的原地转发字。
- `test_remembered_set_protects_young`：年轻子图**不在根集**、仅由 RS 驱动，
  5 轮 GC 后完整存活且地址被更新；去重/屏障剔除；扫描计数证明 80 个无关老对象
  不被 Minor 扫描（`minorScannedObjectCount` 精确等于年轻对象数+晋升数）。
- `test_remembered_set_shrinks_on_promotion` / `_lifecycle_churn`：阈值晋升后
  RS 条目自动剔除至 0；晋升属主扫描时为仍年轻的后继重新登记。
- `test_premature_promotion`：用 To 预算制造耗尽，精确校验提前晋升数量、
  200 节点链跨 young/old 边界完整、RS 不变量。
- `test_generational_mixed_invariant`：两条 40 节点链 + 阈值 2，10 轮中每轮
  校验链拓扑与 `old→young 边数 == RS 大小`，最终全部晋升、RS 归零。
- `test_major_gc_and_compaction`：64 KiB 老年代灌入 4000 个不可达老对象触发
  自动 Major；验证 mark-compact 移动并更新根槽、跨代子图与 RS 重建、压缩后
  老年代仍可分配。
- `test_shared_forward_rs_registration`：压力测试发现的 forwarding 命中分支
  RS 漏登记回归（回退库修复后该测试精确失败 6 项）。
- `stress_gc`：240 轮随机重连 + 新鲜年轻叶子 + 垃圾压力 + 每 10 轮 Major，
  共约 15.7 万项不变量检查。
