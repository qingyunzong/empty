电信信令总线与受限链路消息中间件采用 ASN.1 PER（ITU-T X.691）消除标签与冗余填充，但对齐（ALIGNED）与非对齐（UNALIGNED）模式在字节对齐时机、长度分片与扩展封装上边界微妙。为消息序列化中间件实现零第三方依赖的可嵌入 C++17 ASN.1 PER 编解码内核，支持运行时模式定义驱动与比特级读写缓冲。核心按 ITU-T X.691 实现：1）约束整数：设跨度 `R = ub - lb + 1`，`R == 1` 编 0 比特；非对齐恒用 `ceil(log2(R))` 比特写 `val - lb`；对齐模式下 `R <= 255` 用最小位宽不对齐、`R == 256` 对齐写 1 字节、`257 <= R <= 65536` 对齐写 2 字节、`R > 65536` 先编码字节长度再字节对齐写最小大端整数；2）无约束与半约束长度行列式：`n < 128` 写 1 字节 `0xxxxxxx`，`128 <= n < 16384` 写 2 字节 `10xxxxxx xxxxxxxx`，`n >= 16384` 按 `16384 * m`（`m = 1..4`）分片（首字节 `11000000 | m`）并续写尾段，总长恰为 16384 整数倍时须追加 `0x00` 终止片；3）可扩展结构体与联合体：按序读写扩展存在位、根可选位图、根字段体、扩展附加长度与位图，以及长度前缀加对齐负载包裹的扩展项，使旧模式解码器无损跳过未知扩展并拦截截断码流。测试须覆盖双模式、16384 整数倍分片、前向兼容与畸形码流报错。

---

## 实现说明

本仓库提供上述 PER 内核的完整 C++17 实现，**零第三方依赖**（仅标准库），可作为静态库 `per_kernel` 链接，也可直接把 `src/per_codec.cpp`、`src/schema_codec.cpp` 与 `include/per/` 拷入既有工程。

### 目录结构

- `include/per/bit_buffer.hpp` — MSB 优先的比特级 `BitWriter` / `BitReader`，含字节对齐填充、越界读取即抛错。
- `include/per/per_codec.hpp`、`src/per_codec.cpp` — 规则 1/2 的原语：约束整数、通用长度行列式（含 16K 分片）、X.691 §11.6 正常小非负整数（`nsnnwn`，CHOICE 扩展序号）、§11.8 正常小长度（`nslength`，SEQUENCE 扩展位图计数，小形式为 `0` + 6 位 `count-1`）、§10.2 开放类型块（长度前缀 + 对齐负载）。
- `include/per/schema.hpp`、`src/schema_codec.cpp` — 运行时 `Schema` / `Field` / `Value` 模型与 `per::Codec`，驱动 SEQUENCE（含扩展存在位、根可选位图、扩展计数+位图、逐扩展开放块）与 CHOICE（扩展存在位；根序号用约束整数；扩展序号用 `nsnnwn` 重启编号并以开放块包裹）。
- `tests/test_per.cpp` — 自带极简断言运行器的完整测试（3400+ 检查），`examples/basic_usage.cpp` — 端到端示例。

### 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
# 或直接运行：./build/per_tests && ./build/per_example
```

也可不使用 CMake 直接编译：

```bash
g++ -std=c++17 -Wall -Wextra -Wpedantic -Iinclude \
    examples/basic_usage.cpp src/per_codec.cpp src/schema_codec.cpp -o per_example
```

### 关键线格式向量（测试已锁定）

- 长度分片：`n=16384 -> C1 00`、`32768 -> C2 00`、`65536 -> C4 00`、`131072 -> C4 C4 00`、`100000 -> C4 C2 86 A0`；所有 16384 整数倍均以 `0x00` 尾片结束。
- 约束整数（ALIGNED）：`R=256, v=255 -> FF`；`R=257, v=256 -> 01 00`；`R=65537, v=65536 -> 03 01 00 00`；布尔位后接 `R=256` 值 0 的对齐时机为 `80 00`。
- 可扩展 SEQUENCE 教学样例（`first INTEGER(0..15) OPT, second INTEGER(0..15), third BOOLEAN OPT, ..., fourth INTEGER(0..7), fifth BOOLEAN OPT`，值 `{second=10, third=true, fourth=7, fifth=true}`）：
  - ALIGNED：`B5 03 80 80 E0 01 80`
  - UNALIGNED：`B5 03 80 F0 00 C0 00`
- 可扩展 CHOICE（2 根备选 + 2 扩展）：根 `a=10 -> 28`、根 `b=true -> 60`、扩展 `c=7 -> 80 01 E0`、扩展 `d=OCTET"AB" -> 81 03 02 41 42`。

### 前向兼容与畸形流

- 旧模式解码器按线网中的扩展计数/位图遍历：属于本版本的扩展按模式解码；超出本版本 `extensions` 表的置位项通过长度前缀 `skipOpenType` 整段跳过（CHOICE 未知扩展保留为 `Value::UnknownChoice` 供转发）。
- 截断比特、长度声明超出剩余字节、非法 `0xC0|m` 分片标记（`m` 不在 1..4）、约束偏移越界、尾部非零填充、缺失必填字段等均抛出 `per::PerError`，测试逐一覆盖。
