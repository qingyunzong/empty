# Geneve TLV Offload Library

纯 C++17 标准库实现的 Geneve（RFC 8926）编解码、变长 TLV 策略解析、
顺序无关的 TLV 掩码匹配，以及选项改写重封装。没有第三方依赖，可直接
编译为静态库并嵌入软件交换机、虚拟交换机或智能网卡控制/数据面组件。

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

测试程序不依赖第三方测试框架，覆盖：

- 乱序 TLV 的多条件匹配与全排列
- 选项 C-bit 与外层 C 位矛盾拦截
- 未注册关键选项返回 `geneve::ERR_UNKNOWN_CRITICAL_OPT`
- 未注册非关键选项透明保留/跳过策略
- 0 长度 TLV
- `Opt Len = 63` 的 252 字节选项区
- 最大 124 字节 TLV 数据
- 截断报文、版本错误和 TLV 越界
- 选项改写、长度变化与重封装往返一致
- `OffloadEngine` 的解析、匹配、改写、编码端到端流程

## 线格式约束

- 定长 Geneve 头为 8 字节，所有多字节整数按大端编码。
- Version 必须为 `0`。
- `Opt Len` 以 4 字节字为单位，选项区长度为 `Opt Len * 4`，最大 252 字节。
- 每个 TLV 头为 4 字节：16 位 Class、8 位 Type、3 位保留位、5 位 Length。
- TLV `Length` 以 4 字节字为单位，范围 `0..31`，不含 4 字节 TLV 头；
  单选项数据最大 124 字节。
- Type 的 bit 7 是单选项 C-bit；Type 低 7 位是类型编号。
- 解析器忽略外层和 TLV 保留位；编码器将这些保留位写为 0。
- 当任一 TLV 的 C-bit 为 1 时，合法报文的外层 C 位必须为 1；外层 C 为 1
  但没有任何关键选项时也按汇总位语义拒绝。

## 快速使用

```cpp
#include "geneve/geneve.hpp"

using namespace geneve;

OptionRegistry registry;
SlotId slot = registry.registerOptionDataLength(0x0100, 0x10, 4);

GenevePacket packet;
packet.header.vni = 42;
packet.header.protocol_type = 0x0800;
packet.options.push_back(
    GeneveOption{0x0100, 0x10, false, {0x11, 0x22, 0x33, 0x44}});

EncodeResult encoded = encodeGeneve(packet);
ParseResult parsed = parseGeneve(encoded.bytes, &registry);
if (!parsed) {
    // parsed.status 为具体错误码，例如 ERR_UNKNOWN_CRITICAL_OPT。
    return;
}

FlowMatch criteria;
criteria.setVni(42);
criteria.setOam(false);

TlvMaskMatch tlv;
tlv.option_class = 0x0100;
tlv.type = 0x10;
tlv.data = {0x11, 0x22, 0x33, 0x44};
criteria.addTlv(tlv);

RewritePlan rewrite;
rewrite.options.push_back(OptionRewriteAction::replaceData(
    0x0100, 0x10, {0xFF, 0xFF, 0xFF, 0xFF}));

FlowMatcher matcher;
matcher.addRule(criteria, rewrite, /*priority=*/10);
MatchResult match = matcher.match(parsed.packet, &registry);

if (match.status == GENEVE_OK) {
    applyGeneveRewrite(parsed.packet, match.rule->rewrite);
    EncodeResult output = encodeGeneve(parsed.packet);
}
```

也可以直接使用 `geneve::OffloadEngine` 完成注册表、规则优先级、解析、
匹配、改写和重编码的一站式处理。

## 匹配语义

- VNI 支持值与 24 位掩码；OAM 可精确匹配 `true` 或 `false`。
- TLV 条件按“存在任意顺序的对应选项”判定，因此选项排列不影响流表命中。
- Class、完整 Type 字节和 Length 字段均可配置掩码；默认 Class/Type 精确
  匹配，Length 通配。
- TLV 数据使用逐字节掩码：`(actual[i] & mask[i]) == (pattern[i] & mask[i])`。
- 注册项的 `(Class, Type, ExpectedLen)` 保存在 `OptionBinding` 中，并映射到
  `geneve::MetadataSlot`；该类型固定为 `std::array<std::uint8_t, 64>`，
  库常量限定槽位大小为 64 字节。

## 嵌入方式

- 链接 CMake 目标 `geneve`，其 PUBLIC include 目录为 `include/`。
- 或直接编译 `src/geneve.cpp` 并将 `include/` 加入头文件搜索路径。
- 公共 API 仅使用 C++17 标准库；错误通过 `geneve::GeneveStatus` 返回，
  不依赖异常或第三方运行时。
