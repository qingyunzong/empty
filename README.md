# EWAH64

纯 C++17 标准库、header-only 的 64 位 EWAH 压缩位图内核，适合嵌入列存分析引擎和倒排索引过滤层。

## 压缩格式

压缩流由 RLW（Running Length Word）和紧随其后的原始字组成。每个 64 位 RLW 的布局为：

- bit 0：游程填充值，`0` 或 `1`
- bits 1..32：游程字数（最大 `2^32 - 1`）
- bits 33..63：该 RLW 后连续原始 64 位字的数量（最大 `2^31 - 1`）

`Ewah64` 同时保存精确逻辑位长 `bitSize()`。连续全 0/全 1 字自动并入游程；游程或原始字计数达到上限时自动封口并开始新 RLW。

## 快速使用

```cpp
#include "ewah64/ewah64.hpp"

ewah64::Ewah64 a;
a.appendSetBit(3);
a.appendSetBit(1'000'003);
a.appendWord(~uint64_t{0});

ewah64::Ewah64 b;
b.appendSetBit(1'000'003);
b.appendSetBit(5'000'000);

auto intersection = a & b;
auto united       = a | b;
auto symmetric    = a ^ b;
auto removed      = a - b;
auto inverted     = ~a;

std::uint64_t count = intersection.cardinality();
for (std::uint64_t bit : intersection) {
    // 按升序访问置位下标，不解压为稠密数组。
}
```

`appendSetBit()` 要求位偏移严格递增；`appendWord()` 在下一个 64 位边界追加原始字，若当前逻辑长度未对齐，先以 0 补齐尾字。`appendWords()` 可批量追加对齐的原始字。

## 集合运算语义

`&`、`|`、`^`、`-` 的结果逻辑长度为两个输入逻辑长度的较大值，较短输入在高位按 0 扩展。结果尾字中超出逻辑位长的高位始终清零。`~` 保持原逻辑长度。

集合运算只推进两侧压缩游标，按游程/原始字块的公共区间切分后输出压缩结果：

- 游程对游程直接计算并合并为结果游程
- 游程对原始字块执行块变换
- 原始字对原始字按字计算
- `AND` 遇到全 0 游程、`OR` 遇到全 1 游程时跳过对端原始字块

不会将任一输入展开成稠密的 `bit_size / 64` 字数组。

## 序列化

`serialize()`/`toBytes()` 输出小端字节格式：

```text
"EW64" | version(u32=1) | bit_size(u64) | word_count(u64) |
word_count 个压缩 u64 字
```

`word_count` 是压缩流中的字数（包括 RLW）。`deserialize()`/`fromBytes()` 会检查：

- 指针、头部长度和 magic/version
- 字节长度与 `word_count*8` 是否精确匹配
- 每个 RLW 声明的原始字块是否完整存在
- 游程与原始字总数是否与 `bit_size` 精确对应

截断数据、非法 RLW 和尺寸不一致均抛出 `ewah64::EwahParseError`。

## 构建与测试

```bash
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

测试覆盖大跨度稀疏位、长全 1 游程、不等长集合运算、全部集合运算的朴素位集逐位对照、置位迭代、序列化往返、RLW 上限表示及截断 RLW 拦截。
