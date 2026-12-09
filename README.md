# scsiparse — 嵌入式 SCSI CDB / Sense Data 只读核验库

C++20、header-only、零动态分配的 SCSI 命令与感测帧解析核验组件，面向主机存储
适配器过滤引擎对**不可信外部二进制帧**的只读校验场景。所有入口均为
`constexpr`/`noexcept`，输入以 `std::span<const std::byte>` 表达，库不持有也不
拷贝任何帧内存。

## 核验范围

### CDB（`include/scsiparse/cdb.hpp`）

SCSI 操作码分组码取操作码高 3 位（bits 7..5），长度映射严格按 SPC-4：

| 分组码 | 操作码区间特征 | CDB 长度 |
| --- | --- | --- |
| 0 | 如 `0x00` TEST UNIT READY | 6 字节 |
| 1 | 如 `0x28` READ(10) | 10 字节 |
| 5 | 如 `0xA8` READ(12) | 12 字节 |
| 4 | 如 `0x88` READ(16) | 16 字节 |
| 3 | 仅 `0x7F` 变长 CDB | 8 + Additional CDB Length |
| 2 / 6 / 7 | 保留分组 | 拒绝（`bad_group_mapping`） |

变长 CDB（`0x7F`）专项核验：

- 分组 3 内除 `0x7F` 外的操作码一律 `reserved_opcode`。
- `Additional CDB Length`（byte 7）必须四字节对齐，否则
  `bad_additional_alignment`。
- 架构上限 252（总长 260 字节），可由 `CdbParseConfig::max_additional_cdb_length`
  收紧；越界返回 `additional_length_overflow`。
- 声明总长超过实际缓冲区返回 `truncated`，杜绝越界读。
- `exact_size` 策略可拒绝帧尾多余字节（`exact_size_mismatch`）。

### Sense Data（`include/scsiparse/sense.hpp`）

- 响应码识别：固定格式 `0x70/0x71`（VALID 位置位的 `0xF0/0xF1` 同样接受），
  描述符格式 `0x72/0x73`；其余为 `unsupported_response_code`。
- 固定格式：校验 8 字节头、`ADDITIONAL SENSE LENGTH`（byte 7）与 244 字节
  架构上限，暴露 sense key、INFORMATION、ASC/ASCQ。
- 描述符格式：按大端 16 位附加长度定位描述符区，逐个 TLV
  （type + length + payload）核验，要求描述符链**精确闭合**整个区域：
  描述符越界为 `descriptor_length_mismatch`，残头为 `descriptor_truncated`。
- 多级嵌套：`walk_descriptors` 通过 `ContainerPolicy` 注入容器描述符类型，
  递归核验其 payload 内的子描述符列表同样精确闭合，递归深度由
  `SenseParseConfig::max_descriptor_depth` 限制，超限返回
  `recursion_exceeded`，防止恶意自相似帧耗尽栈。

## 安全保证

- **零未定义行为**：所有多字节整数按字节手工大端拼装，无对齐访问、无类型
  punning；每个下标在解引用前做边界检查。已通过 ASan + UBSan、独立 UBSan、
  TSan 三套插桩验证（含 20 万帧随机模糊与 8 线程并发）。
- **零泄漏 / 零分配**：库路径无 `new`/`malloc`/容器分配，返回的视图仅持有
  调用方帧的子 span；异常安全由 `noexcept` 保证。
- **并发只读**：无可变静态/成员状态，纯函数式接口，多线程解析同一或不同
  帧无数据竞争（TSan 验证）。

## 用法

```cpp
#include <scsiparse/scsiparse.hpp>

auto [cdb, cdb_result] = scsiparse::parse_cdb(frame_span);
if (!cdb_result.ok()) {
    // cdb_result.error / .offset 定位违规
}

auto [sense, sense_result] = scsiparse::parse_sense(frame_span);
if (sense.is_descriptor()) {
    scsiparse::walk_descriptors(sense, [](const scsiparse::DescriptorNode& n) {
        // n.type / n.length / n.payload / n.depth
    }, container_policy);
}
```

同时提供 `(const void*, std::size_t)` 与 `std::span<const std::uint8_t>` 重载。
完整示例见 `examples/example.cpp`。

## 构建与测试

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/scsiparse_bench
```

Sanitizer 插桩（仅作用于测试二进制）：

```sh
cmake -S . -B b-asan -DSCSIPARSE_SANITIZER=asan
cmake -S . -B b-tsan -DSCSIPARSE_SANITIZER=tsan
```

## 吞吐

`scsiparse_bench` 在连续帧流上测量单核校验吞吐（发布构建、`-O3`）。参考机
（GCC 15，x86-64）典型结果显著高于 1200 MiB/s 目标：变长 CDB 流约
2.4–3.7 GiB/s，描述符 sense 流约 1.3–2.2 GiB/s。描述符核验采用不构造节点的
快速闭合计数路径，热路径无栈清零与块拷贝。
