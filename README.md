# smbios_verify

可嵌入的 C++20 只读 SMBIOS 2.x / 3.x 结构表解析与核验库。面向硬件资产合规审计
场景，专门抵御针对 SMBIOS 入口点与紧凑结构记录表的恶意构造输入。

## 防御的攻击向量

| 攻击手法 | 检测点 | 返回错误 |
| --- | --- | --- |
| 入口点锚点伪造（`_SM_` / `_SM3_` / `_DMI_`） | 逐字节锚点比对 | `BadAnchor` |
| 入口或中间结构字节和校验错误 | 全长度 mod-256 字节和 | `BadChecksum` |
| 声明的入口长度越界或小于固定尺寸 | 长度上下界检查 | `BadLength` / `Truncated` |
| 单条结构格式化长度小于 4 字节最小头 | 最小头校验 | `StructureTooSmall` |
| 格式化长度越过物理表尾 | 剩余空间检查 | `StructureLengthOutOfBounds` |
| 双 NUL 终结缺失，扫描器一路读穿表尾 | 有界 SWAR 扫描 | `MissingDoubleNul` |
| 缺少 Type 127 End-of-Table | 终结结构检查 | `Type127Missing` |
| Type 127 之后附加伪造节点 | 终结后尾部审计 | `Type127NotFinal` |
| Type 127 之后的非表垃圾字节 | 尾部审计 | `TrailingBytes` |
| 声明表长与实际解析长度不闭合 | 表长闭合校验 | `TableLengthMismatch` |
| 2.x 结构计数 / 最大结构尺寸造假 | 可选字段强制核验 | `StructureCountMismatch` / `MaxStructureSizeExceeded` |

## 安全保证

- **零越界读**：所有访问都基于调用方缓冲区的显式长度检查；库绝不解引用
  SMBIOS 入口点中记录的物理地址，仅将其作为数据回传给调用方。
- **零未定义行为**：无对齐强制转换、无超宽度移位、无有符号溢出；多字节整数
  通过显式小端字节组装读取。已通过 ASan + UBSan（`-fno-sanitize-recover=all`）
  与单字节变异、随机 blob、逐偏移截断等模糊健壮性测试。
- **零泄漏 / 零分配**：头文件实现不含 `new`/`malloc`/容器，不抛异常，无全局或
  静态可变状态，所有公共 API 均为 `noexcept`。
- **并发安全**：纯函数式、只读、可重入。同一只读缓冲区可被多线程同时核验；
  已通过 ThreadSanitizer（8 线程 × 2 万次）验证无数据竞争。
- **可移植**：仅依赖 C++20 标准库，SWAR 双零扫描与字节序无关，尾字节走标量路径。

## 性能

双 NUL 扫描采用 64 位 SWAR 零字节检测（`(v - 0x01..01) & ~v & 0x80..80`），
整条表为单次线性扫描。单核实测（GCC、`-O3`、`taskset -c 0`，最佳窗口）：

| 负载 | 吞吐 |
| --- | --- |
| 4 KiB 表 | ~8.5 GB/s |
| 1 MiB 表 | ~8.8 GB/s |
| 16 MiB 表 | ~6.5 GB/s |
| 入口 + 32 KiB 连续镜像 | ~7.2 GB/s |

均显著高于每秒 1000 MB 的要求。

## 公共 API

所有函数位于命名空间 `smbios_verify`，同时提供指针 + 长度与 `std::span` 重载。

- `verify_entry(data, size)`：核验入口点（锚点、长度、版本族、校验和，2.x 还含
  `_DMI_` 中间锚点与中间校验和），回填 `EntryInfo`。
- `verify_table(data, size, options)`：核验独立结构表，强制双零终结与 Type 127 闭合。
- `walk_structures(data, size, visitor, options)`：核验同时回调每个 `StructureView`，
  可按 1 基索引读取字符串。
- `verify_entry_and_table(entry_report, table, size, options)`：联合核验，检查表长闭合，
  并可选强制 2.x 结构计数与最大结构尺寸。
- `verify_contiguous_image(data, size, options)`：对「入口点 + 结构表」连续镜像一站式核验。
- `find_double_nul(data, size)` / `checksum8_valid(data, size)`：可单独复用的有界原语。

核验结果统一返回 `VerifyReport`：`ok()`、`error`（`ErrorCode`）、失败 `offset`、
已解析 `structures` 数与 `bytes_consumed`。

### 用法示例

```cpp
#include "smbios_verify/smbios_verify.hpp"

using namespace smbios_verify;

VerifyReport audit(const std::uint8_t* image, std::size_t size) {
    VerifyOptions opts;
    opts.enforce_structure_count = true;   // 强制 2.x 声明的结构计数
    opts.strict_trailing = false;          // 允许 Type 127 后的全零填充
    return verify_contiguous_image(image, size, opts);
}
```

## 目录结构

- `include/smbios_verify/smbios_verify.hpp`：单头文件库（接口 + 实现）。
- `tests/`：136 项断言的单元 / 攻击向量 / 并发 / 模糊测试。
- `benchmarks/`：单核吞吐基准，达不到 1000 MB/s 时以非零码退出。
- `CMakeLists.txt`：INTERFACE 库目标 `smbios_verify::smbios_verify`。

## 构建与测试

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure

# 消毒构建（三选一）
cmake -S . -B build-asan -DSMBIOS_VERIFY_SANITIZER=address
cmake -S . -B build-tsan -DSMBIOS_VERIFY_SANITIZER=thread
cmake -S . -B build-ubsan -DSMBIOS_VERIFY_SANITIZER=undefined

# 基准（可选本机 CPU 调优）
cmake -S . -B build-bench -DSMBIOS_VERIFY_NATIVE_ARCH=ON
taskset -c 0 ./build-bench/smbios_verify_benchmark
```

注：部分沙箱中 LeakSanitizer 无法初始化，可设 `ASAN_OPTIONS=detect_leaks=0`
（库本身不做任何堆分配）。

## SMBIOS 字段偏移依据

- 2.x（31 字节）：入口校验和 `0x04`、EP 长度 `0x05`、最大结构尺寸 `0x08`、
  `_DMI_` 锚点 `0x0F..0x13`、DMI 修订 `0x14`、中间校验和 `0x15`、表长 `0x16`、
  表地址 `0x18`、结构计数 `0x1C`。
- 3.x（24 字节）：入口校验和 `0x05`、EP 长度 `0x06`、主版本 `0x07`、
  表最大尺寸（u32）`0x0C`、64 位表地址 `0x10`。
