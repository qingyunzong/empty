# NSH (RFC 8300) 可嵌入编解码与 SFC 转发库

仅依赖 C++17 标准库的网络服务头（Network Service Header）实现，面向虚拟交换机
数据面：线格式编解码、服务路径转发、固定/变长元数据操作。代码不使用异常承载数据面
错误（返回 `Status`/`Result`），不依赖操作系统或第三方库，可直接静态链接或源码嵌入。

## 目录结构

- `include/nsh/types.hpp`：协议枚举、字段位宽常量、Base/Path 头与 TLV 数据模型、错误码。
- `include/nsh/endian.hpp`：手工大端（network byte order）读写，避免编译器位域布局差异。
- `include/nsh/nsh_packet.hpp` / `src/nsh_packet.cpp`：MD Type 1/2 编解码、TLV 增删改查、重分类。
- `include/nsh/forwarding.hpp` / `src/forwarding.cpp`：SFF 转发表、TTL 处理、SF 服务索引处理。
- `tests/`：零依赖测试框架与覆盖全部需求的用例。

## 构建与测试

```sh
cmake -S . -B build
cmake --build build -j
ctest --test-dir build --output-on-failure
```

库目标 `nsh` 与测试目标 `nsh_tests` 均以
`-Wall -Wextra -Wconversion -Wsign-conversion -Wpedantic -Werror` 编译。

## 线格式要点

- Base Header（4 字节）：`Ver(2) | OAM(1) | U(1) | TTL(6)`、`TTL低2位 | Length(6)`、
  `MD Type(4)`、`Next Protocol(8)`；`Length` 以 4 字节字为单位，MD1 必须为 6，MD2 ≥ 2。
- Service Path Header（4 字节）：`SPI(24) | SI(8)`。
- MD Type 1：固定 16 字节，四个 32 位 Context Header。
- MD Type 2：零或多个 4 字节对齐 TLV，每个 TLV 头为
  `Metadata Class(16) | Type(7) | C/U(1) | 保留(3) | Length(5)`，`Length` 以**字节**计，
  载荷不足 4 字节倍数时补零填充。

### 关于 TLV Length 位宽的 RFC 校正

需求文字将 TLV 的 Length 描述为 7 位，但 RFC 8300 §2.5.1 的实际线格式是
`Type(7) | 未分配/C 位(1) | 保留 RRR(3) | Length(5)`：Length 为 5 位、单位为字节
（最大 31 字节），7 位的是 Type 字段。若按 7 位 Length 实现，第三、四字节将超出 32 位，
物理上无法落线，且与 OVS、VPP、tcpdump 等实现互不兼容。本库严格遵循 RFC 8300 采用
5 位 Length（见 `include/nsh/types.hpp` 的 `kMaxTlvPayloadBytes`），Type 仍为 7 位。
RFC 将该 1 位标志命名为“未分配 U（发送须清零、接收忽略）”，而 SFC 生态历史上称之为
Critical(C) 位；本库按需求保留 `critical` 语义并在代码注释中说明二者关系。

## 转发语义

- SFF（RFC 8300 §2.2）：到达 TTL=0 直接丢弃；每次查表前 TTL 减 1，减后为 0 丢弃；
  存在未知 `C=1` TLV 时返回 `CriticalUnknownMetadata` 拒绝转发；再按 `(SPI, SI)` 查 FIB，
  决策为本地交付 SF、隧道转发下一跳 SFF，或链尾 Decapsulate。
- SF：进入时 `SI==0` 或 `TTL==0` 即拦截丢弃；执行本地处理钩子后将 SI 减 1，SI 减到 0
  返回 `ChainTail` 交由 SFF 解封装；支持通过重分类钩子改写 `(SPI, SI)` 跳转到新 SFP。
- 元数据变更后，`Length` 字段在每次 `encode()` 时按 TLV 实际尺寸与对齐填充自动重算，
  超过 6 位 Length 上限（63 字）时返回 `InvalidLength`。

## 最小用法

```cpp
#include "nsh/nsh_packet.hpp"
#include "nsh/forwarding.hpp"

using namespace nsh;

NshPacket packet = NshPacket::make_md2(/*spi*/ 100, /*si*/ 3);
packet.insert_tlv(0x0001, 0x02, std::vector<uint8_t>{0xAA, 0xBB}, /*critical*/ false);
auto wire = packet.encode();          // Length 已按填充自动重算
auto back = NshPacket::decode(wire.value());

SffForwardingTable fib;
fib.add_local_delivery(100, 3, "firewall");
ServiceFunctionForwarder sff(std::move(fib), /*recognized*/ {{0x0001, 0x02}});
SffResult decision = sff.process(packet);
```
