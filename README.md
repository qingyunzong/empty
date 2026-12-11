# IRIG 106 Chapter 10 Streaming Codec

可嵌入的 C++20 单头文件流式编解码库，面向飞行试验遥测地面站。实现 IRIG 106
Chapter 10 公共数据包结构：

```
0xEB25 | Channel ID | Packet Length | Data Length | Version | Sequence |
Flags | Data Type | 48-bit RTC | Header Checksum | [12-byte Secondary Header]
| Data (Data Length) | Filler | [8/16/32-bit Data Checksum]
```

## 交付内容

- `include/irig106/ch10.hpp`：主要 API，header-only，无动态分配。
- `include/irig106_ch10.hpp`、`include/irig106/ch10_codec.hpp`：便捷转发头。
- `tests/test_ch10.cpp`：校验、错位重同步、逐字节/随机分片、全前缀截断、
  序列号断层、并发、边界长度和随机 fuzz 测试。
- `benchmarks/bench_ch10.cpp`：吞吐基准。
- `tools/ch10_dump.cpp`：流文件解包示例/诊断工具。

## 严格校验

解码器在交付数据包前核验：

- 同步字必须为 `0xEB25`；失配时按字节安全重同步，不会把半个同步字当包头。
- `Packet Length` 必须为完整包长、4 字节对齐、位于解码器边界内。
- `Data Length`、可选 12 字节次头、Filler、头/尾校验和必须闭合：
  `Packet Length = 24 + 12*(次头存在) + Data Length + Filler + 校验和宽度`。
- `Header Checksum`：24 字节主头中除校验字外全部 16 位大端字的算术和。
- `Secondary Header Checksum`：12 字节次头中除校验字外全部 16 位字的算术和。
- `Data Checksum`：由 Flags 低两位选择无/8/16/32 位，覆盖 Data 与 Filler，
  不覆盖主头、次头及校验字本身。
- Flags bit 6（次头时间源）只能在 bit 7（次头存在）时置位。
- Filler 默认只接受 0..3 字节对齐填充；录制器使用固定包长时可开启
  `DecoderOptions::allow_extended_filler`。
- 每个 Channel ID 独立跟踪 8 位 Sequence Number。断层通过
  `PacketView::sequence_continuous`、`sequence_gap` 和 `DecodeStats` 报告，
  不丢弃后续有效遥测包。

所有长度/偏移都在读取前检查；畸形、随机垃圾及任意位置截断输入只会产生
`DecodeError`，不会越界访问。`finish()` 负责报告流尾未闭合包。

## 流式 API

```cpp
#include "irig106/ch10.hpp"

namespace ch10 = irig106::ch10;

ch10::Decoder decoder;
decoder.feed(chunk, [](const ch10::PacketView& packet) {
  // packet.data / packet.secondary_header / packet.filler / packet.packet
  // 视图仅在回调期间有效。
}, [](const ch10::DecodeError& error) {
  // 畸形包、校验失败或截断；流继续安全重同步。
});
decoder.finish();
```

同一个 `Decoder` 不要求输入块边界与包边界一致。整块、任意随机分片和逐字节
输入的包序列、错误序列及统计结果一致。回调中产生的 span 指向输入块或解码器
内部缓冲区，下一次 `feed()` 后失效；需要留存请自行复制。

线程模型：每个 `Decoder` 由单线程顺序使用；不同 `Decoder` 没有任何共享可变
状态，可并发使用。库内无全局缓存、无惰性静态初始化竞争。

## 编码 API

```cpp
ch10::EncodeRequest request;
request.channel_id = 3;
request.sequence_number = 42;
request.data_type = 0x19;
request.relative_time = 0x0000'1234'5678'9ABCu;
request.data = payload;
request.data_checksum_kind = ch10::DataChecksumKind::Bits32;
request.secondary_header = true;
request.secondary_time = 0x1122'3344'5566'7788ull;

std::vector<std::uint8_t> packet = ch10::Encoder::encode(request);
```

嵌入式场景可用 `Encoder::encode_to(request, output_span)`，避免分配；先用
`Encoder::encoded_size(request)` 获取所需空间。

## 资源与性能

- `sizeof(ch10::Decoder) == 118912` 字节（低于 128 KiB，编译期
  `static_assert` 保证）。
- 单包最大 112 KiB；超限包报告 `PacketTooLarge` 后重同步。
- 解码器无堆分配、无锁、无内部线程。
- 本机 Release 基准（GCC 15.2，单核，500k 包）：
  - 整块 32 B 负载、无尾校验：约 32M packets/s
  - 整块 64 B 负载、16 位尾校验：约 22M packets/s
  - 逐字节输入：约 1.2M packets/s
  - 4 KiB 分片、64 B 负载、32 位尾校验：约 15M packets/s

均显著高于 350k packets/s 要求。

## 构建与验证

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/ch10_bench 500000

# ASan + UBSan
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug \
  -DCH10_ENABLE_SANITIZERS=ON -DCH10_BUILD_BENCHMARKS=OFF
cmake --build build-asan -j
ASAN_OPTIONS=detect_leaks=0 ./build-asan/ch10_tests
```

库目标为 `irig106::ch10`（CMake INTERFACE target）。
