现代 MPP 列式分析引擎（参考 Apache Doris / StarRocks Segment V2 架构）在每个有序数据文件（Segment）内组合三种轻量级定位索引：面向复合排序键前缀的稀疏 `ShortKeyIndex`（每 1024 行采样一条截断至固定字节的前缀键）、面向任意列页级的 `ZoneMapIndex`（含 `min`、`max`、`has_null`、`has_not_null`）以及将行号范围映射为数据页偏移的 `OrdinalIndex`；查询扫描器先求 `ShortKey` 候选行号集合，再与各过滤列 `ZoneMap` 及分块布隆过滤器（Bloom Filter）求交，最后通过 `OrdinalIndex` 仅解码命中的极少数列页。请为分析型数据库存储扫描层实现一套可嵌入的 C++17 Segment V2 多级索引构建与行号范围裁剪库（仅依赖标准库，`-Wall -Wextra -Wconversion -Werror`）。核心机制：1）实现带字段截断语义（例如 `VARCHAR` 截断为前 36 字节时的上界偏置修正）的多列复合 `ShortKeyIndex` 二分定位器：输入多列范围/等值/IN 谓词，精确计算不可遗漏的闭区间 `[lower_row, upper_row]`，确保截断前缀绝不引起边界假阴性；2）实现页级 `ZoneMapIndex` 与 `Segment` 级 `ZoneMap` 联合裁剪：支持 `=`, `!=`, `<`, `<=`, `>`, `>=`, `IN`, `IS NULL`, `IS NOT NULL` 以及复合 `AND`/`OR` 析取范式，对 `has_null=true, has_not_null=false` 的全空页精准快速裁剪；3）实现 `RowRanges` 有序不相交区间集合的 `AND`/`OR` 运算与 `OrdinalIndex` 延迟物化（Late Materialization）读取器：先读取过滤列生成最终存活行号集合，再按 `OrdinalIndex` 仅加载命中页的其余投影列。测试须覆盖长字符串前缀截断边界、全 NULL/混合 NULL 页过滤、复合 `AND/OR` 谓词裁剪率验证及零假阴性全量比对。

---

## 实现总览

本仓库提供一个仅依赖 C++17 标准库、可直接嵌入的 Segment V2 多级索引库，
命名空间为 `segment_v2`，头文件位于 `include/segment_v2/`，实现位于 `src/`。

| 组件 | 头文件 | 职责 |
| --- | --- | --- |
| 值与类型 | `value.h` | `INT64` / `DOUBLE` / `STRING` 三态 `Value`（`monostate` 表示 NULL）与类型安全比较 |
| 谓词与 DNF | `predicate.h` | `= != < <= > >= IN IS NULL IS NOT NULL`，AND 组（`Conjunction`）的 OR（`DNF`），SQL 三值逻辑求值 |
| 行号区间 | `row_ranges.h` | 有序、不相交、自动合并相邻段的半开区间集合，支持 `union_with`（OR）与 `intersect_with`（AND） |
| 短键索引 | `short_key_index.h` | 复合排序键的保序字节编码、字段/总字节截断、截断感知二分定位 |
| ZoneMap | `zone_map.h` | 页级与 Segment 级 `min/max/has_null/has_not_null`，单列与多列 DNF 裁剪 |
| Ordinal | `ordinal_index.h` | 行号到数据页的二分映射、区间命中页枚举 |
| Segment | `segment.h` | 构建器与扫描流水线（短键 → ZoneMap → 行级 DNF → 延迟物化） |

## 构建与测试

```bash
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

库目标 `segment_v2` 与测试目标 `segment_v2_tests` 均以
`-Wall -Wextra -Wconversion -Werror` 编译，无第三方依赖。

## 正确性设计

### 1. ShortKey 截断为什么不会假阴性

- 整型/浮点采用大端保序编码（有符号整型翻转符号位，浮点按符号位/取反处理），
  字节序即数值序；`VARCHAR` 直接使用原始字节，按 `varchar_field_bytes`
  做字段截断，并受 `max_key_bytes` 总预算约束（默认均为 36）。
- 截断后的块采样键可能是搜索边界的严格前缀，无法判断真实大小。
  `truncated_compare` 在公共前缀相等时返回“前缀相等（tie）”。
- 下界定位先做标准 `lower_bound`，再 (a) 回退所有与边界前缀 tie 的块，
  (b) 额外回退一个块——因为稀疏索引只采样块首行，前一块仍可能跨过下界。
- 上界定位使用标准 `upper_bound`：截断只会让采样键变短，一旦采样键严格
  大于上界即可整块排除，无需前向修正。
- 上界偏置修正：受约束整型列之后若存在未约束的字符串列，上界用 `0xFF`
  填充至字节预算（下界用 `0x00`），保证不会因边界短于真实键而错误排除。
- 键列上的 `IN` 被展开为 OR-of-EQ，每个点得到独立紧致区间后取并集；
  非键列谓词与 `!=` 不能收缩有序跨度，在短键阶段安全忽略。

定位结果是真实命中行集合的超集（只可能多留、绝不遗漏），最终行级
DNF 求值负责消除假阳性。

### 2. ZoneMap 联合裁剪

- 全空页（`has_null && !has_not_null`）对所有比较/IN 谓词立即裁剪，
  仅 `IS NULL` 保留；混合 NULL 页对 `!=` 与 NULL 测试保持保守。
- DNF 语义：合取式内任一列的 ZoneMap 能否定该谓词即否定整个 AND 组；
  只有所有 AND 组都被否定时才裁剪该页/Segment（OR 语义）。
  多列判定通过 `can_prune_dnf_multi` / `page_can_prune_multi` 实现，
  单列 ZoneMap 只评估引用本列的谓词。

### 3. RowRanges 与延迟物化

- 扫描流水线：Segment 级 ZoneMap 快速失败 → ShortKey 候选行号 →
  页级 ZoneMap 求 AND 证据 → 仅解码存活页的过滤列做行级 DNF →
  得到最终 `RowRanges`。
- `OrdinalIndex::pages_for_ranges` 枚举存活行所在的去重数据页，
  `Segment::materialize` 只解码这些页上的投影列，统计页加载数
  （`filter_pages_loaded` / `projection_pages_loaded`）以便量化裁剪收益。

## 测试覆盖

- `test_short_key.cpp`：36/5 字节 VARCHAR 截断边界、上界偏置、前缀 tie 回退、
  整型+字符串复合键、IN 多点。
- `test_short_key_fuzz.cpp` / `test_segment.cpp`：固定随机种子的 400/200 组
  随机 DNF，逐行与暴力求值比对，验证零假阴性且存活行数精确相等。
- `test_zone_map.cpp`：全 NULL/混合 NULL/均匀页、全部谓词与 AND/OR DNF。
- `test_segment.cpp`：全空页过滤、点查裁剪率（6 页裁到 1 页）、
  延迟物化页节省、Segment 级整段裁剪、Ordinal 页映射。
- `test_row_ranges.cpp`：归一化合并、AND/OR 集合恒等式。
