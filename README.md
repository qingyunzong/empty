# Spatial Hilbert C++17

零外部依赖的可嵌入 C++17 空间键值索引库，提供 2D/3D 多阶 Hilbert 编解码、四叉/八叉树窗口区间分解、`max_ranges` 空隙贪心合并，以及带精准二次过滤的有序 KV 查询层。

## 能力边界

- 2D Hilbert：阶数 `0..31`，坐标范围 `[0, 2^order - 1]`，索引最多 62 bit。
- 3D Hilbert：阶数 `0..20`，坐标范围 `[0, 2^order - 1]`，索引最多 60 bit。
- 同时提供 Z-Order/Morton 2D/3D 基线，用于区间碎片数对比。
- 矩形查询先分解为有序 Hilbert 区间，再由 `std::map<uint64_t, Record>` 做有序扫描；扫描结果按原始坐标进行窗口或欧氏圆二次过滤。
- 构建目标默认启用 `-Wall -Wextra -Wconversion -Wpedantic -Werror`。

## 目录

- `include/spatial_hilbert/spatial_hilbert.hpp`：公共头文件，包含编解码、规划器、合并器和 KV 存储。
- `src/spatial_hilbert.cpp`：库版本符号；核心实现均为头文件内联函数，便于嵌入。
- `tests/test_spatial_hilbert.cpp`：无第三方测试框架的完整回归测试。
- `examples/demo.cpp`：编解码、区间规划、矩形和圆形 KV 查询示例。
- `CMakeLists.txt`：静态库、测试和示例构建。

## 构建与验证

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
./build/hilbert_demo
```

当前环境验证结果：

```text
checks=10131554 failures=0
all spatial_hilbert tests passed
100% tests passed, 1 tests passed out of 1
```

## 编解码示例

```cpp
#include "spatial_hilbert/spatial_hilbert.hpp"

using namespace spatial_hilbert;

constexpr int order2d = 31;
u64 h2 = hilbert2DEncode(order2d, 123456789u, 987654321u);
Point<2> p2 = hilbert2DDecode(order2d, h2);

constexpr int order3d = 20;
u64 h3 = hilbert3DEncode(order3d, 100000u, 200000u, 300000u);
Point<3> p3 = hilbert3DDecode(order3d, h3);
```

2D 使用 Skilling 灰码旋转迭代；3D 使用 3-bit 二进制反射 Gray 八元路径和递归旋转状态表。映射均为双射，并保持相邻索引的曼哈顿距离为 1。

## 矩形区间规划

```cpp
Box<2> window{Point<2>{20, 20}, Point<2>{220, 180}};
PlanOptions options;
options.max_ranges = 8;    // 合并后最多保留 8 个连续一维区间
options.max_depth = -1;     // -1 表示递归到坐标精度；也可设置子块深度阈值
options.min_cell_side = 1;

PlanResult plan = planBox<2>(window, /*order=*/8, CurveKind::Hilbert, options);
for (const Range& range : plan.ranges) {
  // 使用 [range.lo, range.hi] 执行底层有序 KV range scan
}
```

分解规则：

1. 根单元为完整 `2^order × ... × 2^order` 对齐网格。
2. 完全落入查询超矩形的单元直接输出其对齐 Hilbert 代码块 `[h_lo, h_hi]`。
3. 相交单元按四叉/八叉继续细分，直到坐标精度、`max_depth` 或 `min_cell_side` 阈值。
4. 区间按左端点排序并合并相邻块。
5. 预算合并器使用有序集合维护当前相邻区间的 Gap Size（中间跳过的 Hilbert 码数），每次合并最小空隙，直到区间数不超过 `max_ranges`。

所有原始分解区间都被最终区间包含，因此合并只会增加候选扫描范围，不会产生假阴性；KV 层的精准坐标过滤负责去除误扫记录。

## 有序 KV 查询

```cpp
SpatialKeyValueStore<2> store(/*order=*/16);
store.put(Point<2>{10, 20}, "record-value");

const std::string* value = store.get(Point<2>{10, 20});

QueryBox<2> rectangle;
rectangle.min = {0, 0};
rectangle.max = {100, 100};
std::vector<SpatialKeyValueStore<2>::Record> rows =
    store.queryBox(rectangle, options);

CircleQuery<2> circle{Point<2>{50, 50}, /*radius=*/10};
std::vector<SpatialKeyValueStore<2>::Record> circle_rows =
    store.queryCircle(circle, options);
```

`SpatialKeyValueStore` 内部使用 `std::map<u64, Record>` 保存有序 Hilbert/Morton 主键。矩形查询执行窗口二次过滤；圆/球查询先用轴对齐外接盒规划，再用整数饱和平方距离执行精确欧氏半径过滤。

## 测试覆盖

- 2D 0..31 阶、3D 0..20 阶的边界点、随机点和随机码双向往返。
- 2D 1..10 阶与 3D 1..7 阶穷举全部索引，验证双射、往返和所有相邻 `h -> h+1` 的曼哈顿距离为 1。
- 最高阶检查全部递归进位边界，并抽样大量最高阶相邻索引。
- 贪心合并器的最小 Gap 选择、预算约束和原始区间包含性。
- 随机矩形、细直线/平面、浅层递归和 `max_ranges=1..8` 下的规划覆盖。
- 2D 6 阶完整 4096 点与 3D 5 阶完整 32768 点 KV 数据，跨多个预算与暴力扫描结果逐键一致。
- 2D/3D 固定工作负载下，Hilbert 分解碎片总数均低于同深度 Z-Order。

该库不依赖网络、第三方库或代码生成；可直接复制 `include/spatial_hilbert/spatial_hilbert.hpp` 到现有工程，或通过 CMake 链接 `spatial_hilbert` 静态目标。
