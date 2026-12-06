低延迟托管语言运行时为避免全堆停顿（Stop-The-World），采用三色增量标记-清除（Tri-Color Incremental Mark-Sweep）垃圾回收器：对象按白色（未访问）、灰色（已访问但子引用未扫完）、黑色（已访问且子引用全扫完）划分，业务变更器（Mutator）与增量标记步进（Incremental Mark Step）交替运行；为了防止业务代码在标记中途改写对象引用导致“黑对象指向白对象且原路径断开”从而误回收存活对象，必须引入基于起始快照的 SATB（Snapshot-At-The-Beginning）写屏障（在覆写指针 `obj->field = new_val` 之前将旧指针 `old_val` 推入灰色标记栈，并对标记期间新分配对象默认涂黑或涂灰）。请为脚本/虚拟机运行时实现一套可嵌入的 C++17 三色增量标记-清除 GC 与 SATB 写屏障库（不依赖第三方库，`-Wall -Wextra -Wconversion -Werror`）。实现要点：1）设计托管堆对象头、支持强引用图（含任意环状引用）与弱引用表（Weak Map/WeakRef，存活对象保留、死亡目标自动置空）的反射扫描接口；2）实现可按步长预算（Work Budget，例如每次最多扫描 `N` 个对象/字段）推进的增量标记状态机（`IDLE -> MARK_ROOTS -> MARK_INCREMENTAL -> REMARK -> SWEEP_INCREMENTAL -> IDLE`），严格实现 SATB 写屏障、弱引用终结清理以及增量清除阶段新分配对象的防误删颜色协议；3）内置三色不变量与全堆可达性离线交叉验证器（仅用于测试断言）：对比完整 STW DFS 可达集与增量 GC 存活集，严格保证零活对象误删（Zero Soundness Bug）且所有不可达环状垃圾在下轮回收完毕（支持浮动垃圾 Floating Garbage 留至下一周期回收）。测试须模拟 Mutator 高频随机改写指针图、循环引用、弱引用并发失效与小步长增量标记交错运行，验证零悬空引用与内存稳态无泄漏。

---

# 交付实现：`gc_satb` — 可嵌入 C++17 三色增量 Mark-Sweep GC + SATB 屏障

零第三方依赖，仅使用 C++17 标准库；所有目标均以
`-Wall -Wextra -Wconversion -Werror` 编译通过（干净构建 0 warning）。

## 目录

- `include/gc/gc.hpp` — 库公共 API：`GcObject` 对象头/反射扫描接口、`Scanner`、
  `GC` 状态机与预算步进、`Root<T>` 强根句柄、`WeakRef<T>`、`WeakMap<K,V>`、统计。
- `src/gc.cpp` — 状态机、SATB 屏障、标记工作栈、弱引用清理、增量清扫的实现。
- `include/gc/validator.hpp` — 仅用于测试的离线交叉验证器 `gc::testing::CrossValidator`：
  STW DFS 可达集 vs 增量堆存活集、三色不变量、灰栈一致性、跨堆边/悬空检测。
- `tests/test_gc.cpp` — 10000+ 断言的测试与高频随机交错压力测试（确定性种子）。
- `examples/quickstart.cpp` — 最小嵌入示例。
- `CMakeLists.txt` — 构建静态库 `gc_satb`、测试 `gc_tests`、示例 `gc_quickstart`，
  并注册 `ctest`。

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/gc_tests            # 完整测试（约 1 秒内）
./build/gc_tests --quick    # 精简压力模式
./build/gc_quickstart
# 多种子压力：
GC_STRESS_SEED_A=123 GC_STRESS_SEED_B=456 ./build/gc_tests
```

ASan/UBSan 验证（本环境 LSan 受 ptrace 限制，故关闭 leak 检测；
库析构会释放全部堆对象，配合测试的分配/释放记账断言验证无泄漏）：

```bash
cmake -S . -B build-asan -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -O1 -g"
cmake --build build-asan -j
ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=halt_on_error=1 ./build-asan/gc_tests
```

## 嵌入用法

```cpp
#include "gc/gc.hpp"

struct Cell : gc::GcObject {
    Cell* next = nullptr;
    void gcScan(gc::Scanner& s) override { s.visit(next); } // 反射强引用
};

gc::GC gc;
gc::Root<Cell> root(gc);                 // 注册强根槽（RAII）
Cell* a = gc.allocate<Cell>();          // 分配托管对象（GC 拥有存储）
Cell* b = gc.allocate<Cell>();
gc.store(a->next, b);                    // 必须走屏障写：先记录旧指针
root = a;

gc.beginCycle();                         // IDLE -> MARK_ROOTS
while (gc.phase() != gc::Phase::Idle) {
    gc.step(2);                          // 每个切片最多处理 2 个工作项
    // ...此处运行业务 Mutator：所有指针改写都用 gc.store / root.reset...
}
```

弱引用：

```cpp
gc::WeakRef<Cell> w(gc, a);  w.get();    // 目标死亡并在 REMARK 后自动置空
gc::WeakMap<Key, Value> wm(gc);           // 弱键 + 强值（值通过内部根槽保活）
wm.put(key, value);  wm.prune();          // 每周期后清理死亡键映射
```

## 关键设计与正确性

- **对象头**：`GcObject` 基类即对象头，内含 `Color`（白/灰/黑）、`size`、
  稳定 `id` 与侵入式单向链表指针；堆为侵入式链表，分配 O(1) 尾插，清扫用
  `GcObject**` 游标做 O(1) 脱链，并正确维护尾链接。
- **反射图扫描**：`GcObject::gcScan(Scanner&)` 中用 `scanner.visit(ptr)`
  报告每条强引用；标记栈 + 颜色天然处理任意环。
- **预算状态机**：`step(budget)` 每调用最多处理 `budget` 个工作项
  （根槽/待扫灰对象/弱表项/清扫节点），阶段在工作耗尽时自动推进：
  `MARK_ROOTS`（扫描注册根槽）→ `MARK_INCREMENTAL`（灰栈弹出、置黑并扫描）
  → `REMARK`（先闭合增量期间屏障新增的灰工作，再遍历弱表清空白色目标）
  → `SWEEP_INCREMENTAL`（预算化清扫白色对象）→ `IDLE`。
- **SATB 写屏障**：`GC::store`/`writeRoot` 在覆写前调用屏障，把旧指针
  `old_val` 经 `markGray` 推入灰色标记栈（`stats.satbOldRecords` 计数），
  保证起始快照中被覆写断开的旧子图仍被追踪（作为浮动垃圾保留到下一周期）。
  默认同时把新值涂灰（`setClosureMarkNew(false)` 可关闭），以在协作式任意
  交错（含 `WeakRef::get()` 复活）下闭合当前图不动点，严格保证零活对象误删；
  `setSatbEnabled(false)` 可做对照实验（确定性测试验证关闭后旧快照对象当轮回收）。
- **分配颜色协议**：标记阶段分配的对象直接涂灰并入栈（其出边当轮被扫描）；
  清扫阶段分配的对象涂黑（清扫只回收白色，故在途游标绝不会误删新对象）；
  IDLE 分配为白色，由下一周期标记。
- **弱引用**：`WeakEntry` 表在 REMARK 遍历，目标为白色则 `target=nullptr`，
  `WeakRef::get()` 随之返回空；`WeakMap` 键走弱表、值注册内部强根槽，
  `prune()` 移除死亡键并注销值根。
- **离线交叉验证器**（`gc/testing`，仅测试）：`dfsReachable()` 从同一组注册
  根槽出发用反射做完整 STW DFS；`checkSoundness()` 断言 DFS 可达集 ⊆ 堆存活集、
  无跨堆边（零误删/零悬空），并报告 `extraCount`（SATB 浮动垃圾，允许当轮存在、
  下一静止周期后归零）；`checkTriColorInvariant()` 在每个步进边界断言
  黑对象不指白、灰对象数与工作栈一致、无跨堆边。
- **压力测试**：固定种子 `mt19937_64`，数千次屏障保护的随机改边/清边/加边/
  换根/分配/成环/WeakMap 搅动，步长预算 1–3 与 1–3 个 Mutator 动作交错，
  每个步进后运行三色不变量检查、每周期后运行 STW DFS 交叉检查；另有专门的
  随机环状垃圾测试（86 个环在两轮内全部回收）与 12 组多种子 + ASan/UBSan 复跑。
  终态用两次无变更 `collect()` + `WeakMap::prune()` 后断言
  `reachable == heap == liveObjectCount`、弱引用存活数与堆一致、
  `allocated - freed == live`、`bytesAllocated - bytesFreed == liveBytes`
  （内存稳态/无泄漏记账）。
