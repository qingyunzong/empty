# FlashDecoding

一个仅依赖 C++17 标准库的、可嵌入的 CPU 参考实现：面向大模型自回归解码阶段
（每条请求只有一个 Query Token）的 **FlashDecoding Split-K 分页注意力** 与
**数值稳定 LSE 归约**。

它适合作为推理算子库的调度/数值语义参考，也适合作为 GPU 或专用硬件实现前的
CPU golden model。所有浮点归约均使用 `double`，输入/输出可为 `float` 或
`double`。

## 功能

- 两阶段 Split-K：阶段一并发计算 `(batch, query_head, split)` 局部结果，
  阶段二按 `(batch, query_head)` 归约。
- 按请求序列长度自动选择 `num_splits`，也可为测试/调优强制指定
  `1/4/16/64/...`。
- 分页 KV Cache：通过每条请求的 Block Table 读取不连续物理页。
- 支持 MHA、GQA、MQA：`kv_head = q_head / (num_q_heads / num_kv_heads)`。
- 支持滑窗注意力（只保留最近的 `sliding_window` 个 KV Token）。
- 支持 Logit Soft-Capping：`score <- cap * tanh(score / cap)`。
- 多线程任务调度：不同 `(batch, head, split)` 任务并行执行，结果与线程数无关。
- 严格处理空请求、被窗口完全屏蔽的分块（`LSE_s = -inf`）、极大正/负 Logits。

## 数据布局

Query 和输出均为：

```
[batch_size, num_q_heads, head_dim]
```

K/V Cache 使用 token-major 的物理页布局（K 与 V 分别连续存储）：

```
[num_physical_blocks, block_size, num_kv_heads, head_dim]
```

逻辑 Token `j` 对应的物理位置为：

```
physical = block_table[j / block_size]
offset   = j % block_size
index    = ((physical * block_size + offset) * num_kv_heads + kv_head)
           * head_dim + d
```

`block_table` 使用 `std::int32_t`。物理页可以是任意顺序，同一页也可被多条
请求共享（库不做写时复制）。

## 快速使用

```cpp
#include <flash_decoding.h>

flash_decoding::PagedKvCache<float> cache;
cache.k = k_data;                 // [blocks, block_size, kv_heads, head_dim]
cache.v = v_data;
cache.num_blocks = num_blocks;
cache.block_size = 16;
cache.num_kv_heads = 2;
cache.head_dim = 128;

flash_decoding::Request requests[2];
requests[0].kv_len = 1024;
requests[0].block_table = table0; // 64 个逻辑块
requests[0].block_table_len = 64;
requests[1].kv_len = 128;
requests[1].block_table = table1;
requests[1].block_table_len = 8;

flash_decoding::FlashDecodingConfig config;
config.num_q_heads = 8;
config.scale = 0.0;               // 0 表示自动使用 1/sqrt(head_dim)
config.sliding_window = 4096;     // 0 表示关闭
config.logit_softcap = 30.0;      // <= 0 表示关闭
config.num_splits = 0;            // 0 表示自动
config.num_threads = 0;           // 0 表示 hardware_concurrency()

std::vector<float> output(2 * 8 * 128);
std::vector<double> lse(2 * 8);   // 可选
flash_decoding::flash_decoding(cache, queries, requests, 2, config,
                               output.data(), lse.data());
```

也可以使用 `std::vector` 便捷重载：

```cpp
std::vector<float> output;
flash_decoding::flash_decoding(cache, q_vec, request_vec, config, output);
```

## 分块调度

若 `num_splits == 0`，调度器使用：

```
needed = ceil(kv_len / tokens_per_split)
num_splits = clamp(needed, 1, max_splits)
```

默认 `tokens_per_split = 256`、`max_splits = 64`。因此 128K 上下文会自动
使用 64 个分块。`num_splits > 0` 时原样使用（允许分块数大于 Token 数，此时
空分块会产生 `LSE_s = -inf`）。

每个请求独立选择分块数。逻辑区间 `[0, kv_len)` 被均衡切分为连续分块；
滑窗从 `max(0, kv_len - sliding_window)` 开始生效。完全落在窗口之前的
分块不做 KV 扫描，直接写出 `LSE_s = -inf` 与零输出。

## 数值稳定归约

阶段一在线维护局部最大值 `m_s`、指数和 `l_s` 与未归一化累加器，输出：

```
LSE_s = m_s + log(l_s)
O_s   = (sum_j exp(score_j - m_s) * V_j) / l_s
```

阶段二只使用标量 `LSE_s`：

```
M            = max_s LSE_s
LSE_global   = M + log(sum_s exp(LSE_s - M))
weight_s     = exp(LSE_s - LSE_global)
O            = sum_s weight_s * O_s
```

实现中先除以 `sum_s exp(LSE_s - M)`，避免先算 `LSE_global` 再直接取指数造成的
上溢/下溢。以下情况有专门处理：

- 所有分块均被屏蔽（例如空请求或完全在窗口外）：`LSE_global = -inf`，输出为 0。
- 部分分块为 `-inf`：归约时跳过。
- 正无穷 `LSE_s`：避免 `exp(inf - inf) = NaN`。

此外，每条 `(request, query_head)` 会计算一个公共 anchor 分值（滑窗首 Token
的 logit），所有分值先减 anchor 再进入局部 softmax。Softmax 对公共平移不变，
但这样可将“所有 Logits 都是 `1e6`，只有微小差异”一类情况的精度保留到 LSE
归约阶段。

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

测试覆盖：

- 混合长短变长批处理与非连续物理页。
- MHA/GQA/MQA 头映射。
- `num_splits = 1/4/16/64` 与自动调度结果一致性。
- 滑窗跨分块边界、单 Token 窗口、完全屏蔽分块。
- 128K 长上下文。
- 空请求。
- 极大正/负 Logits、极端公共偏移、Soft-Capping。
- 单线程与 2/4/16 线程的结果一致性。
- `float` 与 `double` 标量。

所有正确性用例均与独立的朴素精确注意力参考实现比较，输出最大绝对误差
要求低于 `1e-5`（`float`）；当前测试实际误差约 `1e-8` 量级。
