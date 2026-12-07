# Braun 增量 SSA 构造与化简内核

一个仅依赖 C++17 标准库的嵌入式 Braun 风格增量 SSA 构造器。它不构建支配树，也不计算支配边界；基本块通过 `sealBlock()` 显式封闭，读取尚未能解析的变量时使用占位 φ，并在封闭基本块时批量回填。

## 目录

- `include/braun_ssa.hpp`：公共接口与值/基本块数据结构
- `src/braun_ssa.cpp`：增量构造、平凡 φ 化简、不可规约 φ 环 SCC 化简
- `tests/test_braun_ssa.cpp`：源程序解释器 + SSA 解释器，对照执行验证

## 核心接口

```cpp
#include "braun_ssa.hpp"

braun::SSAConstruction ssa;
auto* entry = ssa.createBlock("entry");
auto* body  = ssa.createBlock("body");
ssa.addEdge(entry, body);

ssa.writeConstant(entry, /*var=*/0, 1);
auto* current = ssa.readVariable(body, 0);          // 未封闭：登记占位 φ
auto* next    = ssa.writeBinary(body, 0, braun::Op::Add,
                                current, ssa.constant(1));
ssa.sealBlock(entry);
ssa.sealBlock(body);                                // 回填并化简待决 φ
```

定义接口：

- `Block* createBlock(std::string name = {})`
- `void addEdge(Block* from, Block* to)`：目标块封闭后禁止再加前驱；重复边会被拒绝
- `Value* writeConstant(Block*, VariableId, int64_t)`
- `Value* writeBinary(Block*, VariableId, Op, Value* lhs, Value* rhs)`：算术与比较指令
- `Value* writeValue(Block*, VariableId, Value*)`：把已有值定义为变量当前值
- `Value* readVariable(Block*, VariableId)`
- `void sealBlock(Block*)`：幂等；声明前驱集合不再增长

内部状态：

- `Block::localDefs`：该块变量到最新 SSA 值的映射
- `Block::sealed`：是否已封闭
- `Block::incompletePhis`：未封闭块中按变量登记的待决 φ
- `Value::uses`：反向使用链；φ 重写时逐个使用点替换
- `Value::replacement`：已删除 φ 的重定向链，读取时路径压缩

## 算法

`readVariable()` 在本地无定义时：

1. 块未封闭：创建占位 φ，写入 `localDefs` 并登记到 `incompletePhis`。
2. 块已封闭且只有一个前驱：直接向上递归查找。
3. 块已封闭且有多个前驱：先创建无操作数 φ 并立即写入 `localDefs` 以打破循环引用，再按 `preds` 顺序递归填充操作数。

`sealBlock()` 先把块标记为封闭，再按前驱顺序回填所有待决 φ，最后运行化简定点：

- `tryRemoveTrivialPhi()`：忽略自身与无定义操作数；若剩余操作数只指向同一个值（或全部无定义），把所有使用者重定向到该值，并递归重检受影响的用户 φ。
- `collapseRedundantCycles()`：在 φ 依赖图上跑 Tarjan 强连通分量（SCC）。若一个 φ 环的所有外部真实操作数都归结为同一个值，且该值自身不依赖此 SCC，则整环坍缩为该外部值；无外部真实值则坍缩为无定义值。分量按反拓扑序处理，从而先解析外部来源环，再解析依赖它的环。该步骤专门处理不可规约循环产生的、仅靠单 φ 平凡性检查无法消除的互引用 φ 环。

常量按值驻留，因此 `φ(7, 7)` 能立即识别为平凡 φ。

## 构建与测试

```bash
cmake -S . -B build
cmake --build build -j
ctest --test-dir build --output-on-failure
```

测试同时解释执行源程序图和构造出的 SSA 图，逐块比较变量环境、逐指令比较结果，并检查：

- 菱形分支（两臂不同 / 相同常量）
- 嵌套循环（`i`、`j`、`sum` 均为循环携带变量）
- 双入口不可规约图（冗余互引用 φ 环必须坍缩）
- 双入口不可规约图（真实循环携带值，φ 环必须保留）
- 嵌套不可规约 SCC
- 自环基本块
- 无定义操作数的平凡 φ 化简
- API 不变量：待决 φ 登记、`sealBlock` 幂等、重复边及封闭块加前驱被拒绝
