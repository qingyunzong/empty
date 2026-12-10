# PPPoE 只读解析核验库（C++20）

面向宽带接入服务器（BRAS/BAS）数据面的 RFC 2516 PPPoE 发现阶段
（Discovery，EtherType `0x8863`）与会话阶段（Session，EtherType `0x8865`）
帧的**只读、零拷贝、零分配**解析与安全核验库。单头文件，可直接嵌入。

## 安全目标与核验项

针对题述三类会导致会话表泄漏的畸形输入，库在返回任何字段视图前逐项核验：

- **固定头部 VER/TYPE**：第 0 字节必须为 `0x11`（VER 高 4 位、TYPE 低 4 位
  各固定为 `1`），否则返回 `BadVersionType`。
- **Code 与 Session ID 约束冲突**：
  - `PADI/PADO/PADR` 的 Session ID 必须为 `0x0000`，否则
    `DiscoverySessionIdMustBeZero`；
  - `PADS/PADT` 与会话数据（Code `0x00`）的 Session ID 必须非零，否则
    `SessionIdMustBeNonZero`；
  - 非 RFC 2516 定义的 Code 返回 `UnknownCode`。
- **变长 Tag 链闭合**：
  - 头部 `Length` 不得超过缓冲区实际剩余字节（`LengthExceedsBuffer`）；
  - 每个 Tag 的 4 字节头与 `Tag-Length` 声明的值都在剩余负载内，杜绝
    `TagValueTruncated` 类越界；
  - 标签链必须以 End-Of-List 精确闭合，悬空标签头、EOL 后冗余字节、
    EOL 长度非零均拒绝（`TagChainNotClosed` / `EndOfListNotNull`）。
- **Host-Uniq / AC-Cookie 资源边界**（`ParsePolicy` 可调）：
  - 重复出现默认拒绝（`DuplicateHostUniq` / `DuplicateAcCookie`），避免
    同键重复插入会话表；
  - Host-Uniq、AC-Cookie 长度受默认上限约束，AC-Cookie 受最小长度约束，
    防止超长/空值耗尽表项。
- **封装一致性**：以太网入口校验 EtherType，支持 802.1Q / QinQ，并核验
  EtherType 阶段与 PPPoE Code 一致（`StageMismatch`）。

## 零越界与并发保证

- 所有读操作在解引用前都基于“剩余长度不变量”做边界检查；畸形输入只会产生
  非 `Ok` 状态码，不会产生越界读。测试在 AddressSanitizer + UBSan 下通过，
  并对合法帧的所有前缀、40 万组随机/变异输入做模糊核验。
- 解析函数为纯函数：无堆分配、无异常、无全局/静态可变状态、无递归。
  返回的 `std::span` 仅别名调用方缓冲（生命周期与缓冲一致）。任意线程可
  同时对各自或同一只读缓冲调用，无需加锁。
- 全部接口 `constexpr`，可在编译期完成常量帧核验（见 `static_assert` 用例）。

## 接口

```cpp
#include "pppoe/pppoe.hpp"

// 裸 PPPoE 帧（从 6 字节固定头开始）
pppoe::ParseResult r1 = pppoe::parse_pppoe(byte_span);

// 完整以太网帧（可选 VLAN）
pppoe::EthernetParseOptions opt;
opt.vlan_mode = pppoe::VlanMode::SingleTag;   // UntaggedOnly / SingleTag / QinQ
opt.policy   = pppoe::ParsePolicy::strict();  // rfc_default / permissive / strict
pppoe::ParseResult r2 = pppoe::parse_ethernet(eth_span, opt);

if (r2) {
    const auto& p = r2.packet;
    // p.host_uniq / p.ac_cookie / p.session_data 均为边界内 span
} else {
    // pppoe::to_string(r2.status) 给出拒绝原因
}
```

`ParsePolicy` 预设：`rfc_default()`（兼容全部合法帧 + 资源上限）、
`permissive()`（仅结构核验）、`strict()`（额外要求 Length 精确匹配、
拒绝 EOL 后任何字节）。

## 构建、测试、基准

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure      # 正确性/并发/模糊测试
./build/bench_pps                                # 单核吞吐基准
./build/parse_frame                              # 集成示例

# 内存安全核验（LSan 在受限沙箱可设 ASAN_OPTIONS=detect_leaks=0）
cmake -S . -B build-san -DPPPOE_ENABLE_SANITIZERS=ON
cmake --build build-san -j && ctest --test-dir build-san
```

参考环境（GCC 15.2，Release，-O2）实测单核吞吐：

| 入口 | 帧/秒 |
| --- | --- |
| `parse_pppoe`（裸帧） | ~1.4 亿 |
| `parse_ethernet`（无 VLAN） | ~1.0 亿 |
| `parse_ethernet`（802.1Q） | ~8400 万 |

均显著高于 60 万帧/秒的要求；实际数字随 CPU、编译器与帧构成变化，
`bench_pps` 以 60 万为通过门槛返回退出码。

## 目录

- `include/pppoe/pppoe.hpp` — 单头文件库（唯一需嵌入的产物）
- `tests/` — 正确性、16 线程并发确定性、随机模糊测试
- `benchmarks/bench_pps.cpp` — 单核 PPS 基准
- `examples/parse_frame.cpp` — 最小嵌入示例
