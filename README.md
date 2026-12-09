# mrt_audit — 可嵌入的 MRT 路由快照只读解析与核验库

一个 C++20、**单头文件、零堆分配、零异常、零全局可变状态**的 MRT（RFC 6396）
路由快照只读核验库，覆盖 RFC 8050 的扩展时间戳（Extended Timestamp）与
ADD-PATH 子类型。面向并发、恶意构造的转储输入，保证无未定义行为、无内存泄漏，
单核校验吞吐实测约 **2.4 GB/s**（要求 ≥ 800 MB/s）。

## 针对的崩溃类

1. **扩展时间戳缺字段**：子类型声明为 ET（TABLE_DUMP_V2 的 `*_ET` 或
   BGP4MP 的 `BGP4MP_ET_*`）但公共头后缺少 4 字节微秒字段 →
   `ExtendedTimestampMissing`。
2. **对等体索引越界绑定**：RIB 条目的 `peer_index` 引用了
   `PEER_INDEX_TABLE` 未声明的对等体（含从未出现对等体表的情形）→
   `PeerIndexOutOfBounds`。
3. **路径属性溢出记录尾界**：RIB 条目 `Attribute Length` 或单个属性 TLV 的
   长度越过当前 MRT 记录边界 → `PathAttributeLengthOverflow`；属性块未闭合、
   TLV 头截断、嵌套结构非法分别返回专用错误码。

## 设计与安全保证

- **严格定界的字节游标**：所有读取经 `detail::Cursor`，每次访问都对照
  `[base, base+size)` 校验；RIB/属性块以独立子窗口打开，其尾界即 MRT 记录
  尾界，因此恶意长度无法扫描到记录之外。
- **零未定义行为**：整数按字节手工拼装（大端），无类型双关、无对齐假设、
  无可越界指针运算；无符号运算不产生溢出 UB。已通过
  `-fsanitize=address,undefined` 下的单元测试与随机模糊测试。
- **零泄漏**：核心库不调用任何分配器（无 `new`/`malloc`/容器），`validate()`
  全程在栈与调用方缓冲上工作；CLI 用 RAII 包装 `mmap`/`munmap`。
- **并发安全**：`validate()` 为纯函数式、可重入，可在多线程中对同一只读
  缓冲或不同缓冲并发调用；无全局状态。
- **吞吐**：单遍顺序扫描、热路径 `noexcept` + `[[unlikely]]` 分支提示、
  无虚函数与异常展开。Release（-O2）实测 512 MiB 快照约 2340 MiB/s
  （≈ 2455 MB/s 十进制）。

## 集成方式

仅需把头文件加入包含路径：

```cpp
#include "mrt_audit/mrt_audit.hpp"

mrt_audit::Result r = mrt_audit::validate(data, size);
if (!r.ok()) {
    // r.error / r.offset / r.record_index 精确定位
}
```

`data` 可以是 `mmap` 的只读映射或任意连续内存；库绝不持有或释放该指针。
亦接受 `std::string_view` 重载。

## 目录结构

- `include/mrt_audit/mrt_audit.hpp` — 全部库实现（单头文件）。
- `src/mrt_audit_cli.cpp` — 只读 `mmap` 命令行核验工具（退出码 0 合法 /
  1 校验失败 / 2 用法或 IO 错误）。
- `tests/test_mrt_audit.cpp` — 33 项单元测试，覆盖全部错误码与 RFC 8050
  子类型矩阵。
- `benchmarks/bench_throughput.cpp` — 单核吞吐基准（内置 800 MB/s 门槛判定）。
- `fuzz/fuzz_stress.cpp` — 多线程并发 + 随机变异模糊；含 libFuzzer 入口
  （`-DMRT_AUDIT_LIBFUZZER=1 -fsanitize=fuzzer`）。
- `examples/embed_example.cpp` — 最小嵌入示例。

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/bench_throughput 512 5            # 512 MiB, 5 趟
./build/mrt_audit_cli <dump.mrt>

# 地址/未定义行为消毒版本
cmake -S . -B build-asan -DMRT_AUDIT_SANITIZE=ON -DCMAKE_BUILD_TYPE=Debug
cmake --build build-asan -j
ASAN_OPTIONS=detect_leaks=0 ./build-asan/fuzz_stress
```

## 核验范围与错误码

公共头定界（`CommonHeaderTruncated` / `RecordLengthOutOfBounds`）、
对等体表结构与保留位、RIB 前缀位长与闭合、对等体索引绑定、属性 TLV 闭合与
知名属性（ORIGIN、AS_PATH/AS4_PATH、NEXT_HOP、MED、LOCAL_PREF、
AGGREGATOR、COMMUNITIES/EXTENDED/LARGE、MP_REACH/MP_UNREACH_NLRI 等）的
嵌套结构。未知 MRT 类型按公共头长度安全跳过；未知 TABLE_DUMP_V2 子类型默认
计数跳过，可经 `Options::allow_unknown_subtypes=false` 改为报错。
完整错误码见 `mrt_audit::Error` 与 `error_name()`。
