# LineFlow — 安全的 C++20 流式调试行号状态机

LineFlow 是一个无第三方依赖、可嵌入的 C++20 静态库，用于解码外部剥离/抽取后的
DWARF 风格调试行号指令流。它把恶意输入中常见的三类故障作为一等安全约束：

- 超长或非规范 LEB128/SLEB128 移位：最多读取 10 个字节，所有移位在固定宽度整数上完成并检查范围。
- 未封闭或长度不一致的扩展操作码：扩展长度先受协议上限和剩余切片边界约束，跨块未完成指令只保留有界前缀。
- 地址/行号步进回绕：PC 缩放、地址加法、有符号行号加法全部使用溢出检查；严格模式拒绝越界行号和缺少终止标记的程序。

库同时提供任意 `std::span<const std::byte>` 一次性切片解码、`StreamDecoder` 分块喂入、
步数配额、输出内存配额、回调 Sink 和内置 `LineTable`。

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/lineflow_bench
```

严格警告与 AddressSanitizer + UndefinedBehaviorSanitizer：

```bash
cmake -S . -B build-san \
  -DCMAKE_BUILD_TYPE=Debug \
  -DLINEFLOW_SANITIZE=ON \
  -DLINEFLOW_WERROR=ON
cmake --build build-san -j
ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 \
UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
ctest --test-dir build-san --output-on-failure
```

本容器中 LeakSanitizer 因 ptrace 限制无法初始化，因此检查脚本显式关闭 leak 检测；
ASan 的越界/use-after-free 检查和 UBSan 仍完整运行。一键脚本会构建 Sanitizer 与 Release
两套目录、运行 CTest、9,320 条变异语料和约 357 万项不变量检查，并执行百万行基准：

```bash
./scripts/run_checks.sh
```

命令行工具读取 LFL1 文件并输出 CSV：

```bash
./build/lineflow_decode sample.lf --chunk 65536
./build/lineflow_decode sample.lf --summary --max-steps 1000000 \
  --max-memory-mib 64
```

## 嵌入 API

```cpp
#include "lineflow/lineflow.hpp"

lineflow::DecodeOptions options;
options.limits.max_steps = 1'000'000;
options.limits.max_memory_bytes = 64ULL * 1024ULL * 1024ULL;

lineflow::LineTable table(options.limits.max_memory_bytes);
const lineflow::DecodeReport report =
    lineflow::decode_line_table(input_span, table, options);

if (!report.ok()) {
    // report.code / report.message / report.bytes_consumed 可直接用于诊断和熔断
    return;
}

for (const lineflow::LineRow& row : table.rows()) {
    // row.address, row.line, row.file, row.column, row.flags
}
```

流式服务不需要先把整个输入拼接到一起：

```cpp
lineflow::LineTable table;
lineflow::StreamDecoder decoder(table, options);

while (true) {
    std::byte chunk[64 * 1024];
    const std::size_t n = read_some(chunk);
    if (n == 0) break;
    auto report = decoder.feed(std::span<const std::byte>(chunk, n));
    if (!report.ok()) return reject(report);
}

const auto final_report = decoder.finish();
```

也可以实现 `lineflow::LineSink`，在每行还原时直接写入服务自己的表或索引，避免额外
保存 `LineRow` 数组。`LineTable` 自身按 `max_memory_bytes / sizeof(LineRow)` 硬限行数，
并控制 vector 容量增长，避免输出表无限膨胀。

## LFL1 线程序格式

LineFlow 定义了一个带版本魔数、语义对齐 DWARF 行号状态机的紧凑二进制契约；测试和
基准使用 `include/lineflow/encoder.hpp` 生成合法流。所有整数均为小端。

固定 16 字节头：

| 偏移 | 长度 | 字段 | 约束 |
|---:|---:|---|---|
| 0 | 4 | magic | `L F L 1`（`4C 46 4C 31`） |
| 4 | 1 | version | `1` |
| 5 | 1 | address_size | `4` 或 `8` |
| 6 | 1 | minimum_instruction_length | 非零，1..255 |
| 7 | 1 | line_base | 有符号 -128..127 |
| 8 | 1 | line_range | 1..255 |
| 9 | 1 | opcode_base | 固定 `13` |
| 10 | 1 | default_is_stmt | `0` 或 `1` |
| 11..15 | 5 | reserved | 必须为零 |

指令编码与 DWARF 标准操作码一致：

- `1 DW_LNS_copy`：输出当前状态行。
- `2 DW_LNS_advance_pc <ULEB>`：地址增加 `ULEB * minimum_instruction_length`。
- `3 DW_LNS_advance_line <SLEB>`：有符号行号步进。
- `4/5/12`：设置 file/column/isa，ULEB 必须落入 uint32。
- `6/7/10/11`：切换 is_stmt、basic_block、prologue_end、epilogue_begin。
- `8 DW_LNS_const_add_pc`：按头参数计算固定 PC 增量。
- `9 DW_LNS_fixed_advance_pc <u16 LE>`：检查式地址增加。
- `13..255`：special opcode，同时计算行增量、PC 单位并输出一行。
- `0 <ULEB length> <extended opcode> <payload>`：扩展序列。
  - `1` `DW_LNE_end_sequence`：要求长度恰为 1，记录结束并重置状态。
  - `2` `DW_LNE_set_address`：载荷为 `address_size` 字节小端地址。
  - `4` `DW_LNE_set_discriminator <ULEB>`。

严格模式要求至少出现一个 end sequence，并且完整切片中的指令都被消费。分块模式下，
跨块指令会从该指令起点重新解析；只有完整指令会更新状态机，因此不会产生半条状态提交。

## 安全与性能数据

- Release（GCC 15.2，Release 优化，16 核容器）：1,000,000 行、1,000,019 字节的
  单字节 special 流，一次性还原最佳约 `32 ms`，64 KiB 分块约 `36 ms`。
- 1 MiB 的百万字节 ULEB 连续续位攻击在读取 10 字节上限后约 `0.003 ms` 拒绝。
- `max_steps=1000` 的百万行流约 `0.014 ms` 熔断；`max_memory_bytes=1 MiB` 在
  32,768 行左右触发内存配额。
- ASan+UBSan 下 9,320 个变异语料、3,575,476 项检查全部通过，无 sanitizer 诊断或
  不变量失败。性能数字随机器和构建模式变化。

## 目录

- `include/lineflow/lineflow.hpp`：公共 C++20 API。
- `include/lineflow/encoder.hpp`：测试/工具用流式编码器。
- `src/lineflow.cpp`：游标、安全 LEB、状态机、配额和流式解码器。
- `tests/test_lineflow.cpp`：语义、边界、配额、分块等价回归。
- `tests/mutation_regression.cpp`：确定性变异指令战役。
- `tests/benchmark_lineflow.cpp`：百万行还原与安全拒绝基准。
- `examples/lineflow_decode.cpp`：CSV/摘要命令行解码器。
- `scripts/run_checks.sh`：消毒、严格警告、CTest、变异和基准一键检查。

## 原始任务要求

符号诊断服务流式载入外部剥离后的二进制调试行号指令流时，恶意注入的超长可变长度整型
移位、未封闭扩展操作码序列及地址行号步进整数回绕会令解析状态机陷入死循环或写爆输出表。
本仓库实现可嵌入的 C++20 流式调试行号状态机解码库，支持任意切片输入、步数与内存双配额
熔断以及严格行号表格还原，并通过地址/未定义行为消毒构建、变异指令回归和百万级性能验证。
