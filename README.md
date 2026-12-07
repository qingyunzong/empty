# rope-kernel — 嵌入式多模式 RoPE C++17 内核

仅依赖 **C++17 标准库**的头文件-only 旋转位置编码（RoPE）内核，面向推理张量引擎的嵌入式部署。

## 能力清单

- 三种频率模式：
  - `rope::Mode::Standard`：标准 RoPE，`inv_freq[i] = theta^(-2i/R)`。
  - `rope::Mode::NtkAware`：NTK-Aware 动态基频缩放，`theta_ntk = theta * kappa^(R/(R-2))`；
    `kappa = max(1, dynamic_length / L_orig)`（动态解码）或 `kappa = s`（静态外推因子）。
  - `rope::Mode::YaRN`：完整 YaRN，NTK-by-parts 分段波长插值 + 注意力温度缩放。
- 两种配对布局：
  - `rope::Layout::NeoX`：半切配对（GPT-NeoX / LLaMA），配对 `(i, i + R/2)`。
  - `rope::Layout::GptJ`：奇偶交错配对（GPT-J），配对 `(2i, 2i+1)`。
- 部分旋转维度：`rotary_dim R <= head_dim H` 且 `R` 为偶数；仅旋转每个 head 的前 `R` 维，
  尾部 `H-R` 维原样透传。
- 变长批处理：扁平张量 `[num_tokens, num_heads, head_dim]` + 每 token 绝对 `position_ids`，
  支持非连续 id（打包的变长序列 / KV 偏移）。
- 增量解码：单 token 多 head 原地旋转，`position` 与历史 KV 缓存槽位偏移对齐；
  另提供无缓存的 `build_position_row` 即时系数行。
- 标量模板 `float` / `double`；热路径裸指针、零分配。

## YaRN 公式（与任务规格逐式对应）

设 `R = rotary_dim`，配对索引 `i = 0 .. R/2-1`（对应 `arange(0, R, 2)` 约定的第 `i` 个频率）：

```
inv_freq[i]   = theta^(-2i/R)
lambda_d      = 2*pi / inv_freq[i]          # 波长（token 数）
r(d)          = L_orig / lambda_d            # 原始窗口内的旋转圈数比
gamma(r)      = clamp((r - alpha) / (beta - alpha), 0, 1)
inv_freq_yarn = (1 - gamma) * (inv_freq / s) + gamma * inv_freq
mscale        = 0.1 * ln(s) + 1.0            # 乘到 cos/sin 系数表
cos[p,i]      = mscale * cos(p * inv_freq_yarn[i])
sin[p,i]      = mscale * sin(p * inv_freq_yarn[i])
```

边界语义对应 YaRN 的 `beta_slow = alpha`（低频圈数边界，默认 1）与
`beta_fast = beta`（高频圈数边界，默认 32）：`r <= alpha` 的低频维走线性插值 `inv_freq/s`
（`gamma=0`），`r >= beta` 的高频维保留原频率（`gamma=1`），中间为连续线性斜坡。
`s = 1` 时混合式恒等且 `mscale = 1`，YaRN/NTK 与 Standard 数值退化等价。

旋转核（两种布局共享同一 2x2 旋转，仅配对索引不同）：

```
out_a = x_a*cos - x_b*sin
out_b = x_a*sin + x_b*cos
```

## 目录结构

```
include/rope/rope.hpp      # 内核：Config / 频率计算 / 系数表 / 旋转与批处理 API
tests/rope_tests.cpp        # 零依赖测试套件（20 万+ 断言），注册为 CTest
examples/rope_demo.cpp      # 三模式用法与不变量演示
CMakeLists.txt              # rope INTERFACE 库 + rope_tests + rope_demo
```

## 构建与测试

要求 CMake >= 3.16 与支持 C++17 的编译器（GCC/Clang），无任何第三方依赖：

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/rope_demo
```

测试套件覆盖任务要求的四项核验（输出中以 `REQ-1` .. `REQ-4` 标记）：

- `REQ-1` `s=1` 退化等价：YaRN 与 NTK-Aware 在 `s=1` 时的频率向量与 cos/sin 表
  （含 `R=16/64/128`、两种布局、退化边界）与 Standard 逐元素一致（容差 `1e-12`）。
- `REQ-2` 旋转正交保范数：两种布局 × 三种模式 × 多组 `H/R`（含部分旋转）× 多个位置，
  双精度范数比误差 `< 1e-11`，逐配对平方范数守恒，透传维位级不变；
  并单独验证 YaRN `mscale` 温度增益恰为 `mscale`、系数满足 `cos^2+sin^2=mscale^2`；
  另有 `float` 路径冒烟。
- `REQ-3` 相对位移内积不变性：`<RoPE(x,p), RoPE(y,p+Δ)>` 与绝对位置无关，
  并与独立参考实现的相对角 `Δ*f_i` 结果一致；`Δ=0` 退化为普通 `x·y`；
  YaRN 温度表下常数 `mscale^2` 增益不破坏位置无关性。
- `REQ-4` 边界连续性：`gamma` 在 `alpha/beta` 处端点值、单侧极限、10 万点稠密扫描
  无跳变且斜率精确为 `1/(beta-alpha)`；合成频率 `f(r)` 在两个钳制节点处斜率符合
  分段线性解析值、无频率跳变；`alpha==beta` 退化为阶跃且无 NaN。

此外还包含：YaRN 公式逐维独立复算（ratio/wavelength/gamma/blend/mscale）、
解析配对旋转与逆旋转、变长非连续 `position_ids` 批处理逐 token/head 对拍、
prefill + 多步 decode 的 KV 缓存偏移对齐端到端校验、NTK 动态基频行为与参数校验。

## 快速使用

```cpp
#include "rope/rope.hpp"
using namespace rope;

Config cfg;
cfg.head_dim = 128;
cfg.rotary_dim = 128;            // 可为 <= head_dim 的偶数
cfg.theta = 10000.0;
cfg.mode = Mode::YaRN;
cfg.layout = Layout::NeoX;       // 或 Layout::GptJ
cfg.scale = 8.0;                 // s
cfg.original_window = 4096.0;    // L_orig
cfg.alpha = 1.0;                 // beta_slow
cfg.beta = 32.0;                 // beta_fast

const Table<double> table = build_table<double>(cfg, /*seq_len=*/8192);

// Prefill / 任意 token 批：x 布局 [num_tokens, num_heads, head_dim]
std::vector<int> positions = {0, 1, 2, 10, 11};  // 允许非连续
apply_rope_tokens(x.data(), num_tokens, num_heads, cfg.head_dim,
                  cfg.rotary_dim, positions.data(), table, cfg.layout);

// 增量解码单 token：position = 历史 KV 缓存已填充槽位数（缓存偏移）
apply_rope_decode(k_new_heads.data(), num_heads, cfg.head_dim,
                  cfg.rotary_dim, /*position=*/cache_length, table, cfg.layout);
```

引擎自带 cos/sin 缓存时，也可直接使用最底层的 `rotate_head_row(x, R, layout, cos_row, sin_row)`
（行长度 `R/2`）接入任意缓存布局；无缓存的单 token 路径可用 `build_position_row` 即时求行。

## 设计说明

- 内核为头文件-only 模板，`rope` 是 `INTERFACE` CMake 目标，消费方只需
  `target_link_libraries(my_app PRIVATE rope::rope)` 并加入 `include/`。
- 所有三角函数与频率合成在 `double` 下完成后再 cast 到 `T`，保证 `float` 引擎的系数精度。
- 越界位置、维度不匹配、非法配置均抛出 `std::invalid_argument` / `std::out_of_range`；
  热路径 `rotate_head_row` 不做检查以保持嵌入式性能，前置条件由上层 API 与 `Config::validate` 保证。
- 本仓库内核与测试均不使用任何第三方库，满足“仅依赖 C++17 标准库”的交付约束。
