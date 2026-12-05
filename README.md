数据中心东西向流量安全审计与网络取证探针通过 ERSPAN（Encapsulated Remote Switched Port Analyzer, `draft-foschiano-erspan`）在三层 IP/GRE 网络上远程镜像交换机端口流量。ERSPAN Type II（协议号 `0x88BE`）与 Type III（协议号 `0x22EB`）的头部布局、平台特定子头及硬件时间戳粒度各不相同，且经 ECMP 路由传输后经常乱序到达。请为网络流量采集引擎实现一个可嵌入的 C++17 GRE + ERSPAN Type II/III 编解码、时间戳归一化与按会话序号重排核心库（仅用标准库，`-Wall -Wextra -Wconversion -Werror`）。实现要点：1）严格按大端位域布局编解码 GRE 头（含 `C` 校验和、`S` 32 位序列号开关）以及 ERSPAN Type II（8 字节：Ver=1、VLAN、COS、En 封装类型、T 截断标志、10 位 Session ID、20 位 Index）和 Type III（12 字节基础头 + 可选 8 字节 Platform Specific Subheader：Ver=2、12 位 VLAN、COS、BSO 错误帧标记、T、10 位 Session ID、32 位 Timestamp、16 位 SGT、P 协议标志、5 位 FT 帧类型、6 位 Hw ID、D 方向、2 位 `Gra` 时间粒度、O 子头标志）；2）多粒度时间戳归一化：依据 Type III `Gra` 字段（`00`=100us、`01`=100ns、`10`=IEEE 1588 混合高低位拼接自 Platform Subheader 的 `Timestamp` 字段）精确换算为统一 64 位纳秒时间戳并处理 32 位低位回绕；3）按 `(SourceIP, SessionID)` 维护有界乱序重排窗口：依据 GRE 32 位回绕序列号重排乱序镜像帧、过滤重复帧、识别丢帧空洞并剥离内层以太网帧载荷。测试须覆盖 Type II/III 含/不含子头比特级往返编解码、三种 `Gra` 粒度换算与 32 位回绕、以及 ECMP 乱序窗口重组与丢包计数。

# ERSPAN Core

单头文件、仅依赖标准库的 C++17 GRE/ERSPAN 编解码与流重组库。

## 目录

- `include/erspan/erspan.hpp`：公共 API。
- `src/erspan.cpp`：编解码、时间戳展开、按会话重排实现。
- `tests/erspan_tests.cpp`：位级、回绕、乱序与丢包测试。

## 构建

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

库目标为 `erspan_core`，并启用 `-Wall -Wextra -Wconversion -Werror`。

## 报文模型

`erspan::Packet` 接收原始 GRE 报文（不含外层 IP 头），`payload` 即 ERSPAN
头之后的内层以太网帧。编码时根据 `type_ii`/`type_iii` 自动选择 GRE 协议号，
也允许显式设置 `gre.protocol_type` 并要求二者一致。

GRE 支持 `C`（校验和）、`K`（32 位 Key）与 `S`（32 位序列号）；`R` 路由字段
不在本库范围内。`C` 置位时，编码会填写覆盖整个 GRE 头与载荷的标准 16 位
Internet 校验和，解码默认校验。校验和字段位置及可选字段顺序遵循
RFC 2784/2890。

Type II 的第一个 32 位字为：

```text
Ver(4) VLAN(12) COS(3) En(2) T(1) SessionID(10)
Reserved(12) Index(20)
```

Type III 的 12 字节基础头为：

```text
Ver(4) VLAN(12) COS(3) BSO(2) T(1) SessionID(10)
Timestamp(32)
SGT(16) P(1) FT(5) HwID(6) D(1) Gra(2) O(1)
```

`O=1` 时紧随 8 字节平台子头。库将 8 字节拆为 `PlatfID(6)`、
`Timestamp upper(32)` 与 `PlatformSpecific(26)`，其中
`timestamp_upper` 用于 IEEE 1588 的秒部分；对 58 位不透明信息可使用
`PlatformSubheader::to_raw()` 与 `from_raw()`。

## 时间戳

`TimestampNormalizer` 对 `00`/`01`/`11` 粒度分别按 100000 ns、100 ns、
1 ns 换算，并在连续 32 位低位回绕时扩展高位。乱序到达的较小低位值会返回
同一展开周期内的回退时间，不推进回绕状态。

`Gra=10` 时，`TypeIIIHeader::timestamp` 是纳秒部分，
`PlatformSubheader::timestamp_upper` 是秒部分，输出：

```text
seconds * 1e9 + nanoseconds
```

无平台子头时，IEEE 1588 归一化返回 `std::nullopt`。

## 乱序重排

`ReorderEngine` 以 `(source_ip, session_id)` 为键。首次序列号确定初始
`next_expected`，后续帧按无符号 32 位序列空间排序，因此天然跨越
`0xffffffff -> 0 -> 1` 回绕。每个会话维护：

- `max_buffered_frames`：最多挂起的帧数。
- `max_sequence_distance`：允许等待的最大序列距离。

重复序列被丢弃并计入 `duplicate_packets`。缓冲区溢出、距离超限或显式
`flush()` 时跳过尚未到达的序列，`lost_packets` 累加缺失帧数，
`gap_events` 累加空洞次数。`push(Packet, ...)` 会自动提取 GRE 序列号、
Session ID，并把内层以太网帧复制到 `ReorderedFrame::payload`。

## 最小示例

```cpp
#include "erspan/erspan.hpp"

erspan::Packet packet;
packet.gre.sequence_present = true;
packet.gre.sequence_number = 42;

erspan::TypeIIIHeader h;
h.vlan = 100;
h.session_id = 7;
h.gra = erspan::TimestampGranularity::HundredNanoseconds;
h.timestamp = 123456789;
packet.type_iii = h;
packet.payload = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x08, 0x00};

auto wire = erspan::encode(packet);
auto decoded = erspan::decode(wire);

erspan::TimestampNormalizer clock;
auto ns = clock.normalize(*decoded.packet->type_iii);

erspan::ReorderEngine engine;
auto ready = engine.push(*decoded.packet,
                         erspan::IpAddress::ipv4(0x0A000001U));
```
