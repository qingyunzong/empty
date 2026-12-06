# tsindex — C++17 时序倒排标签索引与压缩 Posting List

一套无第三方依赖、可嵌入的 C++17 指标监控存储引擎组件，参考
VictoriaMetrics / M3DB 的 Per-Day 倒排索引与分块压缩 Posting List 设计：

- 规范化标签集（排序后的 `label=value`）与 64 位单调 `TSID` 的双向映射；
  相同标签集全局复用同一 `TSID`，按日历天（`YYYYMMDD`）分片登记活跃时间线，
  同日重复写入幂等，历史天的序列不会污染当日查询。
- 每个 `(day, label_name, label_value)` 维护有序 `TSID` 倒排链；Posting List
  按固定 128 个 TSID 分块，块内采用 Absolute-Base + Delta-Varint（ULEB128）
  压缩，块描述符携带 `Block Max TSID` 跳跃索引。
- `PostingIterator::Advance(target)` 通过 Block Max 指数探测（Galloping）+
  二分定位目标块、块内二分，只解压命中块；提供
  `Intersect` / `Union` / `Difference` 与按基数动态排序的多路跳表求交
  `MultiIntersect`、K 路归并 `MultiUnion`，并输出块解码/跳过统计。
- PromQL 风格复合选择器：`=`、`!=`、完整锚定 `=~` / `!~` 正则
  （内置 Thompson NFA 正则引擎，支持字符类、`|`、分组、量词、`\d\w\s`、
  POSIX 类、锚点与 `\b`），并精确实现缺失标签语义
  `foo=''`（缺失或空值）与 `foo!=''`（仅非空）。
- 软删除 Tombstone 在求交结果上统一过滤；查询结果与全量暴力扫描逐 TSID 一致。

编译选项严格通过 `-Wall -Wextra -Wconversion -Werror`（CMake 目标已内置）。

## 目录结构

```
include/tsindex/
  types.hpp         Label/LabelSet 规范化、FNV 哈希、DayId/TSID 类型
  varint.hpp        ULEB128 Varint 编解码
  regex.hpp         无依赖 MiniRegex（AST + Thompson NFA，全串匹配）
  matcher.hpp       Matcher / Selector 与 PromQL 选择器字符串解析
  posting_list.hpp  分块 Delta-Varint PostingList、Block Max 跳过迭代器
  set_ops.hpp       Intersect/Union/Difference、MultiIntersect/MultiUnion
  index.hpp         TimeSeriesIndex：按天分片索引、TSID 映射、Tombstone、查询规划
  tsindex.hpp       一次性包含全部头文件的伞形头
tests/test_tsindex.cpp  14 个测试用例（26k+ 断言）
examples/demo.cpp       可运行的嵌入示例
```

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j
ctest --test-dir build --output-on-failure
```

也可以不依赖 CMake 直接编译测试（与验收标志完全一致）：

```bash
g++ -std=c++17 -Wall -Wextra -Wconversion -Werror -Iinclude \
    tests/test_tsindex.cpp -o /tmp/tsindex_tests && /tmp/tsindex_tests
g++ -std=c++17 -Wall -Wextra -Wconversion -Werror -Iinclude \
    examples/demo.cpp -o /tmp/tsindex_demo && /tmp/tsindex_demo
```

> 注：按运行环境要求，临时产物请放到 `$TMPDIR`；仓库内 `build/` 已加入
> `.gitignore`。

## 使用示例

```cpp
#include "tsindex/tsindex.hpp"
using namespace tsindex;

TimeSeriesIndex index;
const DayId day = DayFromYmd(2026, 12, 7);

// 写入：相同标签集（任意顺序）返回同一个全局单调 TSID；同一天重复写幂等。
Tsid tsid = index.AddSeries(day, LabelSet{
    Label{"__name__", "cpu_usage"},
    Label{"env", "prod"},
    Label{"host", "web-0001"},
});

index.MarkTombstone(tsid);                 // 软删除
index.Seal();                              // 可选：立即压缩所有脏天分片

// 字符串选择器或程序化 Selector 均可；正则按 PromQL 语义整串锚定。
QueryResult result = index.Query(
    day, R"({__name__=~"cpu.*|mem.*", env!="dev", host=~"web-[0-9]+\"})");
for (Tsid id : result.tsids) { /* 已过滤 Tombstone，且按 TSID 有序 */ }

// 直接使用压缩 Posting List 的跳表迭代器与集合运算。
const PostingList* p = index.GetPosting(day, "__name__", "cpu_usage");
PostingIterator it = p->begin();
it.Advance(12345);                         // 仅解压目标块，O(log blocks + log B)
SetOpStats stats;
auto common = IntersectPostingLists(*p, *index.GetPosting(day, "env", "prod"), &stats);
```

## 语义约定

- `LabelSet::Get(name)` 对缺失标签返回 `""`，因此 `foo=""` 命中显式空值与
  缺失该标签的全部序列；`foo!=""` 只命中带非空值的序列；`foo!="bar"` 也会
  命中缺失 `foo`（等价于空串不等于 `bar`）。
- `=~` / `!~` 为完整匹配（模式整体匹配标签值，等价于 RE2 的
  `^(?:pattern)$`）；内置引擎覆盖 PromQL 常用正则语法。
- 每个天分片持有 `all_postings` 作为当日全集，`!=` / `!~` 与空值等价集合通过
  `Difference` / `Union` 物化候选，再与直接命中的倒排链一起按基数升序进入
  `MultiIntersect`。
- 查询统计 `QueryResult::intersect_stats` 与 `PostingIterator::Stats()`
  暴露 `blocks_decoded` / `blocks_skipped` / `advance_calls`，可用于验证
  跳块效果。

## 测试覆盖与实测结果

`ctest` 全部通过（14 个用例、26,949 项断言，0 失败），关键验证：

- Varint 编解码边界值、20 组随机集合运算与 `std::set_*` 完全一致；
  `Advance` 与 `std::lower_bound` 在随机目标上完全一致。
- 跳块计数精确验证：100,000 个顺序 TSID（782 块）上 `Advance(99999)`
  仅解码 2 个块、跳过 780 个块；稀疏链求交实测解码 7 块、跳过 1557 块。
- 十万级（Day1 100,000 + Day2 20,000，全局 115,000 条唯一标签集）写入、
  幂等重写、跨天 TSID 复用与按天隔离；14 个混合匹配器（含正则+负标签组合）
  的索引结果与全量暴力扫描逐 TSID 一致，并断言 14 组精确基数
  （如 `cpu_usage AND prod` = 8334、`cpu.* AND env!="dev" AND zone=~"cn.*"`
  = 16667）；另有 300 组随机选择器 + 200 个 Tombstone 的对拍。
- 压缩比：顺序 Delta 链约 7.8×（raw 1,600,000 B → 206,122 B）；
  十万级真实标签索引总体约 5.8×（raw 10,560,000 B → compressed 1,812,816 B，
  120,434 条 PostingList / 129,464 块）。
- Tombstone 过滤在小样本、十万级组合查询与随机对拍中均与
  “暴力扫描结果减去 Tombstone”完全一致。

性能参考（容器内 g++ 15.2 `-O0` Debug 构建）：100k 写入约 1.2–1.6 s，
全量 Seal 约 0.3–0.5 s；14 组“索引查询 + 100k 暴力对拍”总计约 2.5–3.4 s。
Release（`-O2`）下显著更快。
