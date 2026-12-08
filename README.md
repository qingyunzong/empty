# dwarfline

可嵌入的 C++20 DWARF `.debug_line` 行号程序状态机解码库，面向崩溃符号化后台对
被截断 / 恶意构造输入的加固需求。无异常、无 RTTI、无第三方依赖，所有越界与溢出
都以 `ErrorCode` 优雅退回，不产生未定义行为或死循环。

## 能力范围

- 单元头：32 位 DWARF 单元长度（DWARF64 显式拒绝并报错）、版本 v2/v3/v4/v5。
- v5 头：`address_size`、`segment_selector_size`、内容描述符表、目录表、
  文件名表（含 `DW_FORM_line_strp` / `DW_FORM_strp` / `DW_FORM_string` 及
  data/flag/block 等数值形态）。需要 CU 侧 `.debug_str_offsets` 基址的
  `strx`/`addrx` 形态以 `UnsupportedForm` 明确退回。
- v2–v4 头：传统 NUL 终止目录表与文件名表、标准操作码操作数长度表。
- 全部标准操作码（含 v5 `DW_LNS_add_view`）、扩展操作码（`end_sequence`、
  `set_address`、`define_file`、`set_discriminator`，未知扩展按长度安全跳过）、
  特殊操作码（含 `opcode_base`/`line_range` 配对的完整检查）。
- 重建地址 → 源码文件 / 行 / 列 / isa / discriminator / 标志位矩阵，并提供
  二分地址查询；多单元节区可一次解码并合并为扁平查询表。

## 加固保证

- LEB128 硬上限 10 字节：第 11 个续接字节报 `LebTooLong`；末字节载荷超出
  目标整数宽度报 `LebOverflow`（含 SLEB 符号位规范化检查）。
- 全部地址 / 行 / 操作数推进使用 `__builtin_*_overflow` 与无符号范围检查，
  行号有符号增量在无 UB 的前提下计算（不依赖有符号移位或有符号溢出）。
- `opcode_base == 0`、`line_range == 0`、
  `maximum_operations_per_instruction == 0` 均在使用前拒绝，杜绝除零。
- 扩展操作码零长度报 `BadExtendedOpcode`；其载荷长度受单元边界约束，
  未知子操作码按声明长度跳过，不会越界或死循环。
- 文件 / 目录索引在每次行发射时校验；v5 稀疏目录索引按规范保留原值。
- 所有读取经有界 `Cursor`，表项截断统一报 `Truncated`；单元长度不覆盖完整
  程序报 `BadUnitLength`。
- 内存受双预算约束：状态机工作集（头表 / 字符串池 / 描述符）默认
  `scratchBudget = 2 MiB`，行矩阵另有独立 `rowBudget`，超预算报
  `MemoryBudgetExceeded` 而非抛异常。

## 集成方式

仅需 `include/` 与 `src/dwarfline.cpp`，加入任意 C++20 目标即可：

```cpp
#include "dwarfline/dwarfline.hpp"

dwarfline::DecodeOptions opts;
opts.lineStrSection = lineStrBytes;   // v5 line_strp 时提供
opts.strSection = debugStrBytes;      // strp 时提供
auto result = dwarfline::decodeLineSection(debugLineBytes, opts);
if (!result) {
    LOG(dwarfline::errorMessage(result.error()));
    return;
}
if (const auto* row = result.value().find(faultAddress)) {
    // row->file->name, row->line, row->column ...
}
```

输入字节以 `std::span<const uint8_t>` 传入，库不持有也不拷贝整段输入；仅对
`strp` 引用的字符串按需复制到随 `LineProgram` 存活的分块字符串池。

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/dwarfline_bench 1000000
```

Sanitizer 构建（含 UBSan 有符号移位 / 溢出 / 边界检测与 ASan）：

```bash
cmake -S . -B build-san -DDWARFLINE_SANITIZE=ON
cmake --build build-san -j
ASAN_OPTIONS=detect_leaks=0 ctest --test-dir build-san --output-on-failure
```

Fuzz：

```bash
# 无 libFuzzer 环境下的确定性变异回归（可配合上面的 sanitizer 构建）
./build/dwarfline_fuzz

# 真正的 libFuzzer 目标（需 clang）
cmake -S . -B build-fuzz -DDWARFLINE_FUZZER=ON -DCMAKE_CXX_COMPILER=clang++
cmake --build build-fuzz -j
./build-fuzz/dwarfline_fuzz corpus/
```

## 性能与预算

在 Release（`-O2`）下，100 万活动行的矩阵重建稳定在约 50–65 ms（目标
90 ms 内，实测机器与负载会有波动）；地址查询索引在程序天然有序时线性构建，
仅在检测到乱序地址时才回退到排序。状态机单实例工作集默认不超过 2 MiB，
行矩阵预算由调用方按规模显式配置。

## 源码布局

- `include/dwarfline/dwarfline.hpp`：公共 API、错误码、行 / 文件 / 目录结构。
- `src/dwarfline.cpp`：有界游标、LEB128、预算池、v2–v5 头解析与状态机。
- `tests/dwarfline_test.cpp`：v4/v5 正常路径与全部错误退回、随机变异回归。
- `bench/bench.cpp`：百万行状态机重建基准。
- `fuzz/fuzz_target.cpp`：libFuzzer 目标兼独立变异冒烟程序。
