# SP-GiST Point Quadtree + `allTheSame` 分裂引擎（C++17，零依赖）

一套可嵌入的、头文件优先（header-only）的 C++17 空间数据库索引层，严格按
PostgreSQL SP-GiST 的抽象操作模型实现点四叉树（Point Quadtree），并完整实现
`allTheSame`（“全同”内元组）防死循环分裂协议。仅依赖 C++17 标准库，可用
`-Wall -Wextra -Wconversion -Werror` 干净编译。

## 能力清单

- **SP-GiST 四操作接口**（`include/spgist/spgist_model.hpp` 定义抽象契约，
  `include/spgist/quadtree.hpp` 的 `PointQuadtreeOperations` 实现）：
  - `choose(ChooseInput&)`：普通内部节点按前缀（分裂质心）做 NE/NW/SW/SE
    象限路由；`allTheSame` 节点用确定性轮询游标把新键均匀分散到 4 个等价槽位
    （对应 SP-GiST 核心在 allTheSame 元组上随机选择等价子节点的策略，但更均衡）。
  - `picksplit(PickSplitInput)`：叶子页满时以**质心**为前缀，用与
    PostgreSQL `getQuadrant()` 一致的边界约定（`x==cx` 归东侧、`y==cy` 归北侧）
    划分四象限；若所有点落入同一象限**且坐标完全相同**，置 `allTheSame=true`
    并按 `i % 4` 轮询均分，从根因上消除海量重复坐标导致的无限递归分裂。
  - `inner_consistent(InnerConsistentInput)`：点查只放行目标象限；矩形查询按
    象限半空间与 Bounding Box 相交裁剪；多边形查询先用多边形包围盒做保守裁剪；
    `allTheSame` 节点放行全部 4 槽。
  - `leaf_consistent(LeafConsistentInput)`：精确相等 / Box 包含 / 射线法
    点在多边形内的叶子级精确判定。
- **空间查询**：精确点查（返回全部重复副本）、矩形范围查询、多边形包含过滤
  （射线法，支持凹多边形），遍历使用显式栈，无递归深度风险。
- **流式 k-NN（Order-By-Distance）**：`KnnIterator` 基于 `std::priority_queue`
  最小堆做 best-first 遍历；内部节点入堆键为查询点到象限半空间的距离下界
  （对应 SP-GiST ordered scan 的 `distances[]`），叶子点以精确距离入堆；
  `next()` 按需产出下一个最近点，不全量排序；支持 `k` 上限或全流（`k=0`）。
- **物理删除与回收**：`erase()` 物理删除一个相等元组（叶子内 swap-remove），
  空叶子页立即摘除，父内部节点无活槽时自底向上回收；`eraseAll()` 删除全部副本。
  普通节点按象限单路径删除，`allTheSame` 节点遍历全部等价槽。
- **不变量自检**：`PointQuadtree::validate()` / `validateTree()` 检查
  叶子非空且不超容量、内部节点至少一个活槽、坐标有限，并对**每个非
  `allTheSame` 内部节点**验证其每个槽位下的**所有子孙点**都严格落在该节点
  前缀对应的象限半空间内（与 `quadrantOf()` 同一套边界谓词）。
- **统计**：`stats()` 给出点数、节点/内部/叶子数、`allTheSame` 节点数、
  最大深度（边数）、最大叶子大小。

## 目录结构

```
include/spgist/
  geometry.hpp       # Point2 / Box / Polygon / Quadrant / 距离与半空间数学
  spgist_model.hpp   # Node/LeafNode/InnerNode、查询类型、SP-GiST 操作抽象接口
  quadtree.hpp       # PointQuadtreeOperations、PointQuadtree 引擎、
                     # KnnIterator 堆迭代器、stats/validate
  spgist.hpp         #  umbrella 头
tests/test_spgist.cpp# 110+ 组断言、114 万+ 次检查的自包含测试套件
examples/demo.cpp    # 嵌入用法演示
CMakeLists.txt       # 接口库 + 测试 + demo + CTest（严格警告标志）
```

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

也可直接运行 `./build/spgist_tests`（返回码 0 表示全部通过）与
`./build/spgist_demo`。手动严格编译单个 TU：

```bash
g++ -std=c++17 -Wall -Wextra -Wconversion -Werror \
    -Iinclude your_app.cpp -o your_app
```

## 快速使用

```cpp
#include <spgist/spgist.hpp>
using namespace spgist;

PointQuadtree tree(/*leafCapacity=*/16);
tree.insert(Point2{1.0, 2.0});
for (int i = 0; i < 100000; ++i) tree.insert(Point2{7.0, 7.0}); // 重复堆

tree.validate();                                   // 不变量自检
auto exact = tree.pointQuery(Point2{7.0, 7.0});    // 100000 个副本
auto box   = tree.rangeQuery(Box{0, 0, 10, 10});   // Bounding Box
Polygon poly{{Point2{-10,-10},{10,-10},{10,10},{-10,10}}};
auto inside = tree.polygonQuery(poly);             // 多边形包含

KnnIterator it = tree.knn(Point2{7.1, 6.9}, /*k=*/10);
while (auto hit = it.next()) {                     // 流式距离递增
    // hit->point, hit->distanceSquared
}

tree.erase(Point2{7.0, 7.0});                      // 物理删除一个副本
```

## 测试覆盖与实测结果（g++ 15.2，Release）

`spgist_tests` 共约 114 万次 `CHECK`，全部通过，耗时约 1.7 s（CTest）。
关键场景：

- **海量重复坐标触发 allTheSame 防死循环**：120,000 个完全相同的
  `(1234.5, -678.25)`（叶容量 8）插入约 6 ms 完成；生成 6,549 个
  `allTheSame` 内部节点、19,648 个叶子，最大深度 8（`≈ log_4(N/C)`），
  `validate()` 全部象限不变量通过；点查返回 120,000 个副本；全流 kNN
  距离均为 0。另测 20,000 个非整数二进制不可精确表示的重复点 `(0.1,0.3)`
  与 5 点小页面的 `[2,1,1,1]` 轮询结构，以及 `eraseAll` 后整树回收为 `nullptr`。
- **极端偏斜深度控制**：140,098 点混合集（120k 均匀簇 + 20k 微簇 +
  92 个 `2^i` 指数链 + `1e12` 天文离群点，簇先插入、离群后插入）最大深度
  15（断言上限 48）；64 点 `2^i` 指数链（容量 8）深度 10（上限 24）；
  40,000 点共线整数线**乱序插入**深度 14（上限 24）且范围计数精确。
  另保留单调顺序插入的对抗用例（容量 256，深度 311，断言
  `≤ 2N/C + 64`）：SP-GiST 本就是非平衡索引，该 O(N/C) 链是质心分裂在
  单调顺序输入下的已知形态；引擎插入为迭代式（无递归栈风险），校验与
  查询全部正确。
- **k-NN 与暴力全扫 100% 一致**：50k 均匀随机（容量 8）、30k 重复+5k 随机
  边缘、20k 对数偏斜三组数据，对多个查询原点（原点/网格外/数据点/重复坐标）：
  全流 `takeAll()` 产出 N 个点且每个 `distanceSquared` 与暴力排序结果
  **逐元素精确相等**（同一 `distanceSquared` 双精度运算），点多重集完全
  一致；`k∈{1,2,5,17,100}` 的 `next()` 前缀距离序列与暴力前 k 完全一致；
  并验证“只调用一次 `next()` 即得到全局最近”的按需流式语义。
- **其他**：四操作契约的定向单测（四象限、9 同点轮询 `[3,2,2,2]`、
  边界 tie 约定、Box/多边形 mask）；250 组随机 Box + 4 种多边形与暴力
  过滤的多重集比对；600 点（含 200 重复）随机乱序物理删除并每 50 步对照
  模型、最终整树回收；20,000 次小坐标域 insert/erase/query 随机模糊
  （高频 allTheSame）并周期性 `validate()` + kNN 对照；手工构造违例树验证
  自检能报告象限半空间违例，而 allTheSame 节点按协议豁免。

## 设计说明

- **边界约定即不变量**：`quadrantOf()`、`pointInQuadrantRegion()`、
  `boxIntersectsQuadrant()`、`distanceSquaredToQuadrant()` 共用同一套
  `>=`/`<` 规则，保证“路由到槽 q ⇒ 点属于 q 的半空间”在分裂、查询、
  删除、校验四条路径上完全一致。
- **allTheSame 协议**：仅在“同象限且坐标全等”时置位；分裂时忽略象限归属
  改为轮询均分；该节点前缀不再具有判别力，故查询/kNN 下界一律放行全部槽
  （kNN 下界取 0），插入由游标轮询均衡。校验器对该类节点豁免象限约束，
  与 PostgreSQL 文档中 “all-the-same inner tuples” 语义一致。
- **kNN 正确性**：堆中节点键是其子树区域的合法距离下界，点键是精确距离；
  最小堆弹出的点候选即全局下一最近，因此距离序列与暴力排序严格同序
  （等距并列顺序任意，距离值多重集一致）。
- **嵌入性**：全部为头文件 + 内联实现，无全局状态、无异常之外的资源管理
  （`unique_ptr` 拥有节点），拷贝被删除、可直接以源码或 INTERFACE 库方式集成。
