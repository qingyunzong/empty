# RTCP XR (RFC 3611) codec and burst/gap analyzer

一个可嵌入实时媒体传输监控栈的 C++17 库，纯标准库实现，覆盖：

- RTCP XR 报文头（`PT=207`）及 Loss RLE（Type 1）、Duplicate RLE
  （Type 2）、Packet Receipt Times（Type 3）、Statistics Summary
  （Type 6）、VoIP Metrics（Type 7）报告块的网络字节序编解码。
- 16 位 RTP 序列号的模 `65536` 回绕区间和块级 `T` thinning。
- 动态规划最优 Loss RLE 压缩：在 14 位游程块和 15 位位向量块之间
  选择最少 16 位字的编码，并生成全零终结块及 32 位对齐填充。
- RFC 3611 的 `Gmin` burst/gap 状态机，支持逐包流式输入、均值突发/
  间隙时长、固定点速率/密度以及报告窗口切换。
- 防御性解析：块长度必须位于 XR 报文边界内，固定长度块校验长度，
  RLE 终止块、游程越界和位向量非零尾部填充都会被拒绝。

## 构建

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

库目标为 `rtcp_xr`（别名 `rtcp_xr::rtcp_xr`），公共头文件为
`include/rtcp_xr/rtcp_xr.hpp`。`include/rtcp_xr.hpp` 和
`include/rtcpxr.hpp` 是转发头，可任选其一包含。

编译选项使用 `-Wall -Wextra -Wconversion -Werror`。

## 编解码示例

```cpp
#include <rtcp_xr/rtcp_xr.hpp>

using namespace rtcp_xr;

std::vector<bool> received(20, true);  // true = received, false = lost
received[3] = false;

auto block = make_loss_rle_block(0xA0B0C0D0U, 65530U, received, 0);
if (!block) {
    return;  // 区间无法用一个 16 位序列号窗口表示
}

RtcpXrPacket packet;
packet.sender_ssrc = 0x01020304U;
packet.blocks.push_back(*block);

const auto wire = serialize_packet(packet);
const auto parsed = parse_packet(wire);  // std::optional<RtcpXrPacket>
```

`LossRleReportBlock::received` / `DuplicateRleReportBlock::received`
保存的是 thinning 之后实际报告到的逐包布尔状态；`begin_seq` 包含，
`end_seq` 不包含，均按模 `65536` 解释。也可以手工填写块后调用
`serialize_block` / `parse_block`。

单独使用最优 RLE 编码器：

```cpp
std::vector<uint16_t> chunks = encode_rle_chunks(received);
std::vector<bool> decoded;
std::string error;
const bool ok = decode_rle_chunks(
    chunks, received.size(), decoded, &error);
```

返回的 `chunks` 是主机序 16 位字，已经包含终止全零块；当非空块数为
偶数时再追加一个全零字以保证 32 位对齐。

## Burst/gap 分析

```cpp
GminBurstGapAnalyzer analyzer(/*Gmin packets*/ 16, /*packet spacing ms*/ 20.0);
analyzer.begin_window(/*start time ms*/ 0.0);
analyzer.on_packet(PacketStatus::Lost, 0.0);
analyzer.on_packet(PacketStatus::Received, 20.0);
// ...
BurstGapMetrics metrics = analyzer.metrics(/*report end ms*/ 1000.0);

analyzer.fill_voip_metrics(voip_block);
```

判定规则遵循 RFC 3611：

- burst 以丢失/迟到丢弃包开始和结束，内部不包含连续 `Gmin` 个正常接收包；
- gap 中的孤立丢失/丢弃包前后各有至少 `Gmin` 个正常接收包，会话首尾
  按“前后已有 `Gmin` 个正常接收包”处理；
- 因此孤立的单个丢包处于 gap，而两个丢包之间若不足 `Gmin` 个正常包，
  它们同属一个 burst。

`BurstGapMetrics::loss_rate`、`discard_rate`、`burst_density`、
`gap_density` 使用 RFC 的 0..255 左置小数点固定值；时长字段为毫秒均值，
四舍五入并限制到 16 位。

调用 `finish_window(report_end_ms)` 会返回当前窗口结果并从
`report_end_ms` 开始新窗口，避免 burst/gap 统计跨报告边界累积。

## 测试覆盖

- 序列号 `65530 -> 14` 等回绕区间和 `T=2/3` thinning。
- 任意长度 RLE 往返、游程/位向量动态规划最优字数、32 位补齐。
- 随机突发丢包与均匀丢包的最优压缩字数对比。
- RFC 附录 64 包示例的 burst/gap 分类、全丢、全收及窗口切换。
- 篡改块长度越过 XR 复合报文边界、截断报文、非法 RLE 块等防御拦截。
