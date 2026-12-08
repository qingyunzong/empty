IEEE 802.15.4 物理帧最大载荷仅 127 字节，难以直接承载 40 字节 IPv6 头与 1280 字节 MTU；6LoWPAN 通过 `LOWPAN_IPHC` 变长位域压缩与适配层分片打通低功耗无线传感网与 IPv6 互联。为嵌入式网络栈开发纯 C++17 标准库的 6LoWPAN 编解码与分片重组内核。头部压缩严格遵循 RFC 6282：按 13 位 IPHC 调度头（`TF`/`NH`/`HLIM`/`CID`/`SAC`/`SAM`/`M`/`DAC`/`DAM`）动态省略或还原流量类别、流标签、固定跳数（`1`/`64`/`255`）与可选上下文扩展（`SCI`/`DCI`），并结合 16 槽前缀上下文表及 16 位短地址/EUI-64 地址完成源目的单播和组播地址的省略压缩与还原；`NH=1` 时按 `LOWPAN_NHC` 编解码扩展头与 UDP 头（含 `0xF0B0..0xF0BF` 4 位端口压缩与校验和省略）。分片层遵循 RFC 4944，支持 `FRAG1`/`FRAGN` 切片及按 `(link_src, link_dst, datagram_tag, datagram_size)` 乱序重组，拒收重叠分片与越界总长并按 60 秒逻辑时钟回收超时槽位。测试须覆盖全地址模式往返、上下文切换、UDP 压缩与重叠分片对抗用例。

## 模块结构

纯 C++17 标准库实现，无第三方依赖。

- `include/sixlowpan/types.hpp` — IPv6/链路地址、16 槽上下文表、IPv6 包与编码提示。
- `include/sixlowpan/iphc.hpp` / `src/iphc.cpp` — RFC 6282 `LOWPAN_IPHC` 编解码：
  `TF`（流量类别/流标签四种省略形态）、`NH`、`HLIM`（内联或固定 `1`/`64`/`255`）、
  `CID`+`SCI`/`DCI` 上下文扩展、`SAC`/`SAM` 与 `DAC`/`DAM` 全部地址模式，
  覆盖单播（无状态/有状态、短地址与 EUI-64 IID 派生）及组播
  （DAM `00/01/10/11`，含 Solicited-Node 与 RFC 3306 有状态组播）。
- `include/sixlowpan/nhc.hpp` / `src/nhc.cpp` — `LOWPAN_NHC`：IPv6 扩展头
  （HBH/Routing/Fragment/Dest-Options/IPv6/No-Next-Header）与 UDP 头，
  支持 `0xF0B0..0xF0BF` 4 位端口压缩及 UDP 校验和省略（C 位）。
- `include/sixlowpan/fragment.hpp` / `src/fragment.cpp` — RFC 4944 `FRAG1`/`FRAGN`
  切片与重组。重组键为 `(link_src, link_dst, datagram_tag, datagram_size)`；
  内部片按 8 字节对齐网格放置，短末片定位到确定性尾部偏移；重叠或无合法槽位
  的分片一律拒收并丢弃整个重组槽；越界总长返回 `Oversize`；
  通过可注入逻辑时钟（`IClock`/`ManualClock`）按 60 秒回收超时槽位。

## 构建与测试

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

四个测试可执行文件：`test_iphc`（全地址模式/上下文/TF/HLIM 往返）、
`test_nhc`（UDP 端口与校验和压缩、扩展头链、Fragment NHC）、
`test_fragment`（顺序与乱序重组、键隔离、重叠对抗、越界、60 秒超时、网格对齐）、
`test_integration`（IPv6/UDP → IPHC+NHC → 分片 → 乱序重组 → 解码的端到端往返）。

## 设计说明

RFC 4944 的 `FRAGN` 头不携带偏移字段，除末片外所有分片等长且按 8 字节边界排列，
因此接收方将每个内部片放入第一个完全空闲的对齐网格槽，短末片放入
`datagram_size - payload_length` 的确定性位置。该模型支持末片提前等乱序交付；
对于内容不可区分的等长内部片，协议本身不携带可判定其原始槽位的信息，
任何无法放入合法空闲槽位的到达片均按重叠处理，保证不会静默破坏重组缓冲区。
