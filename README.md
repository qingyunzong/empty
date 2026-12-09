# boxstream — C++20 迭代式 ISO BMFF 盒结构解析库

面向内容安全网关的可嵌入解析库，用于对上传的 ISO 分层盒式媒体流
（MP4/ISOBMFF，`moov/trak/mdia/minf/stbl/...`）做结构化解析。核心目标是
在恶意构造的超大 64 位扩展长度、越界声明、负向偏移嵌套与深层嵌套输入下，
做到**零崩溃、有界内存、微秒级拒绝**。

## 威胁与对策

| 攻击向量 | 库内强制机制 | 拒绝码 |
| --- | --- | --- |
| 伪造超大 `largesize` 导致 `pos + size` 加法回绕 | 所有偏移/长度/配额累加走 `checked::add_u64`，溢出即拒 | `IntegerOverflow` |
| 声明长度超出父容器边界 | 每轮以 `parent_end` 为合法区域；先查头部是否落在区域内，再强制 `box_end <= parent_end` | `BoxExceedsParent` / `TruncatedHeader` |
| `size<8`、`largesize<16`、高位置 1 的“负长度” | 头部字段合法性校验，长度一律按 `uint64_t` 无符号解释 | `InvalidBoxSize` |
| 负偏移 / 反向嵌套环路 | 绝对偏移单调不减，每轮游标至少前进一个箱头；显式栈帧而非递归 | 结构不变量 + `DepthLimit` |
| 递归读取栈溢出 | 纯迭代 `for(;;)` + `std::vector<Frame>` 显式栈；`max_depth` 默认 48、硬上限 4096 | `DepthLimit` |
| 按箱/载荷分配导致内存耗尽 | 解析器只持有 `O(depth)` 栈帧，不复制载荷；箱数、总字节、单箱长度、累计声明四重配额 | `BoxCountLimit` / `ByteQuotaExceeded` |
| 数据在任意网络缓冲区边界断开 | `ChunkSpanReader` 接受任意 `span<span<byte>>`，多字节整数与跳过自动跨块拼接 | `TruncatedHeader` / `TruncatedPayload` |

安全判定全部发生在任何载荷跳转或大块分配之前，因此非法结构通常在一次
16 字节头部解析内被拒绝。

## 目录结构

- `include/boxstream/`：公共 API（头文件即可见全部接口）
  - `types.hpp`：`FourCC`、`BoxInfo`、`Limits`、`ParseOptions`、`ParseReport`、观察者/容器回调
  - `error.hpp`：`ErrorCode` 与 `Error`（错误上报不做堆分配）
  - `checked.hpp`：64 位溢出检查与区间包含判定
  - `reader.hpp`：`IByteReader`、`ChunkSpanReader`（跨任意切块）、大端解码
  - `parser.hpp`：迭代式解析引擎与便捷入口
  - `boxstream.hpp`： Umbrella 头
- `src/box_parser.cpp`：解析引擎与内置 ISO 容器表
- `tools/boxdump.cpp`：命令行树状打印/冒烟工具（支持 `--chunk N`）
- `examples/embed_example.cpp`：嵌入用法示例（含三块切分）
- `tests/`：确定性单元/攻击向量测试、随机畸形嵌套回归、拒绝延迟基准、夹具
- `scripts/verify.sh`：一键构建 + 普通/ASan 双套验证

## 快速使用

```cpp
#include <boxstream/boxstream.hpp>

// chunks 可以是网络分块、scatter-gather 或任意切点的缓冲区链；
// 每个 span 也可以只有 1 字节。
std::vector<std::span<const std::byte>> chunks = ...;

boxstream::ParseOptions options;
options.limits.max_depth = 32;          // 最大嵌套深度
options.limits.max_box_count = 100000;  // 箱总数配额
options.limits.max_total_bytes = 64u << 20;
options.resolve_container = &my_container_resolver; // 可选：私有容器分类
options.observer = &my_observer;        // 可选：事件统计/审计

boxstream::ParseReport report = boxstream::parse_chunks(chunks, options);
if (!report.ok()) {
  // report.error.code / .offset / .depth 即首个拒绝点
  audit(report.error.offset, boxstream::to_string(report.error.code));
}
```

也可以直接解析连续缓冲：`boxstream::parse_buffer(data, options)`，或实现
`boxstream::IByteReader` 对接自有流式源（如环形缓冲、mmap、网络流）。

容器识别：内置 `moov/trak/mdia/minf/stbl/edts/udta/ilst/tref/mvex/moof/
traf/mfra/dinf/sinf/schi/iprp/ipco` 等纯容器，以及带固定附加头的
`meta`（+4）、`stsd`（+8）、`dref`（+8）。未知类型默认按叶箱跳过；
通过 `ContainerResolverFn` 可声明任意自定义/私有容器及其附加头长度。

## 构建与测试

要求 C++20 编译器（已在 GCC 15.2 验证；CMake ≥ 3.20）。

```bash
# Release 普通构建
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure

# AddressSanitizer + UndefinedBehaviorSanitizer 构建
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug -DBOXSTREAM_ASAN=ON
cmake --build build-asan -j"$(nproc)"
ctest --test-dir build-asan --output-on-failure

# 一键双套验证（可选 LONG=1 追加 2×10 万次随机回归）
bash scripts/verify.sh
```

命令行工具：

```bash
./build/boxdump tests/fixtures/sample_nested.bin            # 树状结构
./build/boxdump file.mp4 --chunk 1 --max-depth 32           # 逐字节切块解析
```

## 嵌入方式

- 作为 CMake 子工程：`add_subdirectory(boxstream)` 后链接 `boxstream::boxstream`。
- 安装后链接：`cmake --install build --prefix <prefix>`，使用
  `<prefix>/include/boxstream` 与 `<prefix>/lib/libboxstream.a`
  （外部 C++20 程序链接已验证）。
- 核心解析入口 `parse_stream/parse_buffer/parse_chunks` 均为 `noexcept`；
  内部仅有的堆分配是受深度上限约束的栈帧 vector，其 `bad_alloc` 也会被
  兜底为 `ErrorCode::AllocationFailure` 而非终止进程。

## 验证结果（本环境实测）

- 单元测试 `boxstream_unit_tests`：**1929 项检查、0 失败**；覆盖合法嵌套树、
  合法夹具**全部切点**两段切分穷举、逐字节切块、全部确定性攻击向量。
- Release `ctest`：**5/5 通过**（单元、2 万次随机畸形回归、微基准、CLI 冒烟、嵌入示例）。
- ASan+UBSan `ctest`：**5/5 通过**，无内存越界/UAF/UB 报告。
- 随机畸形嵌套回归：ASan 下额外运行 **100k（种子 20261209，528,668 项不变量
  检查）+ 100k（种子 42，527,918 项）**，叠加 ctest 内置 2×20k，累计约
  **24 万例**随机畸形/变异/任意切块输入，**零崩溃、零不变量违例**。
  拒绝码分布覆盖 `IntegerOverflow`、`BoxExceedsParent`、`DepthLimit`、
  `BoxCountLimit`、`ByteQuotaExceeded`、`InvalidBoxSize`、`TruncatedHeader`、
  `ContainerHeader` 全部类别。
- 拒绝延迟微基准（Release `-O2`，每用例 2 万轮）：最差用例平均 **0.229 µs**
  （约 229 ns），多数攻击路径 60–230 ns，满足微秒级拒绝。

> 注：当前沙箱的 ptrace 限制使 LeakSanitizer 无法初始化；CTest 在 ASan
> 构建中默认设置 `ASAN_OPTIONS=detect_leaks=0`。ASan 的越界/UAF 检测与
> UBSan（`-fno-sanitize-recover=all`）全程开启且未触发。

## 设计取舍

- `size == 0` 按 ISO 语义本应延伸到文件尾；在受父边界约束的网关解析中，
  默认将其解析为“延伸到当前 enclosing region 末尾”，保证游标单调且不越界；
  设置 `Limits::zero_size_extends_to_boundary = false` 可改为直接拒绝。
- 库只做结构解析与强制校验，不解析具体媒体载荷（`avcC`、`mdat` 等作为
  不透明字节跳过），避免把媒体编解码的复杂攻击面引入网关结构层。
- `IByteReader` 是最小接口，可对接任意流式数据源；`ChunkSpanReader` 为
  非 owning 视图，调用方需保证底层缓冲在解析期间有效。
