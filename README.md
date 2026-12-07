# Constrained Decoding PDA Runtime

纯 C++17、零第三方依赖的约束解码运行时。它把 JSON / JSON Schema 语法编译为字符级下推自动机（PDA），
沿 BPE/字节级词表的前缀树增量计算合法 Token 位图，并提供可嵌入采样管线的快照与任意历史回滚能力。

## 能力范围

- 任意深度嵌套 JSON 对象、数组、字符串、转义、Unicode 代理对、严格数值和字面量。
- 递归 JSON Schema 风格约束：对象字段类型、`required`、`additionalProperties`、数组 `items`。
- 字节级 UTF-8 增量解码，支持多字节字符跨 Token、Token 内跨多个语法终结符（例如 `": {"`）。
- 基于词表字节 Trie 的共享前缀跃迁与不可达分支剪枝，输出 `ceil(V/64)` 个 `uint64_t` 组成的紧凑位图。
- 同一完整 PDA 配置的掩码缓存；缓存命中后可直接复用 `shared_ptr<const TokenMask>`。
- 不可变 PDA 配置句柄 + 持久化栈帧节点 + 不可变输出句柄；快照创建和恢复均为 O(1) 指针切换。
- 将非法 Token 的 logit 原地置为 `-inf`，合法 logit 保持不变。

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/cd_demo
./build/cd_benchmark
```

`cd_tests` 包含：

- PDA 合法/非法 JSON、深度 512 嵌套、UTF-8 分片和跨终结符测试。
- 优化 Trie 掩码与逐 Token 暴力 PDA 枚举的逐位等价测试。
- 2000 次随机快照恢复/单步重放，以及 300 层深栈的 500 次随机回滚。
- 48 个富 Schema 随机掩码引导片段和 32 个深度随机片段；每个随机状态都比对暴力掩码，
  最终输出由 `tests/independent_validator.hpp` 中的独立递归下降严格校验器验证。
- Debug、Release、ASan/UBSan 构建均已通过；测试当前为 `20,900` 项检查、零失败。

## 快速嵌入

```cpp
#include "cd/constrained_decoding.hpp"

auto schema = cd::json_object(
    {cd::json_property("name", cd::json_string()),
     cd::json_property("tags", cd::json_array(cd::json_string()))},
    {"name", "tags"}, /* additional_properties= */ false);

cd::TokenVocab vocab;
vocab.add("<eos>", /*stop=*/true);
vocab.add("{");
vocab.add("\"name\"");
vocab.add(":");
vocab.add("\"Alice\"");
vocab.add(",");
vocab.add("\"tags\"");
vocab.add("[");
vocab.add("\"x\"");
vocab.add("]");
vocab.add("}");

cd::ConstrainedDecoder decoder(std::move(vocab), schema);

for (int step = 0; step < 128; ++step) {
  std::shared_ptr<const cd::TokenMask> mask = decoder.current_mask();

  std::vector<float> logits(decoder.vocabulary().size(), 0.0f);
  decoder.apply_current_mask(logits);  // 非法 ID 被置为 -inf

  // 这里接入采样器：argmax、temperature/top-p/top-k 或自定义 RNG。
  const std::vector<int> legal = mask->legal_ids();
  const int token_id = legal[0];

  if (!decoder.consume(token_id)) {
    break;  // 正常情况下掩码中的普通 Token 一定会被 PDA 接受
  }
  if (decoder.vocabulary()[token_id].stop || decoder.finished()) {
    break;
  }
}

std::string json_text = decoder.output();
```

束搜索或采样拒绝回滚时：

```cpp
cd::DecoderSnapshot snapshot = decoder.snapshot();
// ... 尝试分叉、多 Token 校验或束搜索扩展 ...
decoder.restore(snapshot);  // 恢复 PDA 栈、词法状态、UTF-8 状态和输出前缀
```

## 语义约定

- 普通 Token 合法：从当前 PDA 配置开始，按原始字节顺序消费整个 Token 后没有状态错误。
  Token 可以停在字符串、数值、Unicode 转义或多字节 UTF-8 的中间前缀；这是跨 Token 边界所必需的。
- `stop=true` 的 EOS/特殊终止符仅在 PDA 处于稳定接受配置时合法：UTF-8 解码器无待完成序列、
  根值已完整且 Schema 必填约束全部满足。
- 词表中的 `TokenSpec::text` 应是 Token 拼接后得到的原始 UTF-8/字节文本。
  对 GPT-2 式 byte-level BPE，应先把词表中的 byte-to-unicode 符号映射回原始字节，再构造 `TokenVocab`。
- 对象键重复、尾逗号、未知字段（当 `additional_properties=false`）、缺失必填字段和非法 JSON 均会被拒绝。

## 代码结构

- `include/cd/json_schema.hpp`：递归 Schema 与构造器。
- `include/cd/pda.hpp`：Mode、PDA 栈帧、UTF-8/词法状态、字符级步进器、配置哈希/相等和 `PdaEngine`。
- `include/cd/vocab_trie.hpp`：`TokenVocab` 与有序字节前缀树。
- `include/cd/mask.hpp`：`TokenMask` 位图、`MaskCompiler` Trie DFS、缓存和 logit 应用。
- `include/cd/decoder.hpp`：采样管线门面、完整快照与回滚。
- `tests/independent_validator.hpp`：不共享 PDA 实现的独立严格 JSON/Schema 校验器。
- `tests/test_*.cpp`：单元、掩码等价、回滚和端到端属性测试。
- `examples/demo.cpp`：掩码 + argmax 最小采样循环。
- `examples/benchmark_mask.cpp`：大词表 Trie/缓存/位图性能示例。
