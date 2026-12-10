# IKEv2 安全流式编解码与 RFC 7383 分片重组

面向隧道控制面网关的 C++20 可嵌入库，实现 RFC 7296 IKEv2 二进制报文链、SA
Proposal/Transform/Attribute 严格解析与 RFC 7383 `SKF`（Payload Type 53）多分片安全
重组。库为 header-only、无第三方依赖，核心解析路径使用 `std::span` 零拷贝视图。

## 安全边界

- 所有长度字段先做整数边界检查，再构造 `span` 或推进游标；声明长度超过 IKE 报文或父
  子结构时直接返回错误，不做越界读写。
- 严格校验链式 `Next Payload`、载荷长度、报文长度和末端约束；`SK(46)`/`SKF(53)`
  按加密终端载荷处理，不会把其内部 `Next Payload` 误当成外层链继续解析。
- SA 解析同时校验 Proposal/Transform 的 `Last Substruc` 合法值（Proposal：`0/2`，
  Transform：`0/3`）、声明长度、计数和实际结构边界；标记与长度/剩余字节不一致即拒绝。
- Transform Attribute 正确区分 AF=0 的 TLV 与 AF=1 的 2 字节 TV；默认拒绝零长 TLV
  属性和 Key Length 为 0 的 TV 属性。
- SKF 校验 `Fragment Number != 0`、`Total Fragments != 0`、`Number <= Total`，并限制
  策略允许的最大总片数；绝不为伪造的 `Total` 预先分配数组。
- 重组表按序号稀疏存储，重复序号不覆盖已有片段；同序号不同内容标记冲突但保留首份。
  `Total` 增大时按 RFC 7383 丢弃旧组并以新片重启，其他冲突可配置拒绝。
- 每会话限制组数、单组字节、会话字节，并可接入跨会话 `MemoryBudget` 全局配额；过期组
  TTL 回收，避免残缺分片长期占用内存或造成状态死锁。
- `FragmentReassembler` 内部带互斥；`FragmentSessionRegistry` 按会话 ID 隔离独立重组器
  和配额，支持多会话并发。ThreadSanitizer 下并发回归无竞争。

库不内置 IKE 密码算法、密钥协商或 ICV 校验。真实部署中，宿主应先验证并解密每个 SKF，
再把解密后的连续块交给 `FragmentReassembler::submit` 合并；`FragmentPacketReceiver`
提供从外层 IKE 报文提取 SKF 控制字段和不透明保护段的封装层。

## 构建与验证

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel "$(nproc)"
ctest --test-dir build --output-on-failure
./build/ikev2_bench 1000000
```

ASan + UBSan：

```bash
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug \
  -DIKEV2_ENABLE_SANITIZERS=ON
cmake --build build-asan --parallel "$(nproc)"
ASAN_OPTIONS=detect_leaks=0:halt_on_error=1:abort_on_error=1 \
UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
ctest --test-dir build-asan --output-on-failure
./build-asan/ikev2_fuzz_regression 100000
```

一键执行 Release 测试、性能基准和 ASan/UBSan 模糊回归：

```bash
./scripts/verify.sh
```

当前交付环境（g++ 15.2、Linux x86_64）实测：

- 179 项单元检查全部通过；普通 CTest 2 个测试目标通过。
- ASan+UBSan 下 179 项检查与 10 万轮畸形/分片模糊迭代无 sanitizer 诊断。
- ThreadSanitizer 下 179 项检查及 3 万轮模糊迭代无数据竞争。
- 208 字节、含 2 个 Proposal、6 个 Transform 和多个属性的链式报文，Release 单线程
  全量 SA 详细解码约 `5.0e6 ~ 5.3e6 messages/s`（`taskset -c 0`，200 万次），
  高于 `400000 messages/s` 目标约 12 倍。

该沙箱的 LeakSanitizer 无法使用 ptrace，因此上述 ASan 命令显式关闭 `detect_leaks`；
AddressSanitizer 越界/释放后使用和 UndefinedBehaviorSanitizer 仍完整启用。

## 快速使用

```cpp
#include <ikev2/ikev2.hpp>

using namespace ikev2;

ParseOptions options;
MessageView message;
Error error = decode_message(packet, options, message);
if (error != Error::Ok) {
    // error_message(error) 提供稳定的错误原因
}

for (const PayloadView& payload : message.payloads) {
    // payload.type / payload.next_payload / payload.body
}
for (const SaView& sa : message.sas) {
    for (const ProposalView& proposal : sa.proposals) {
        for (const TransformView& transform : proposal.transforms) {
            for (const TransformAttributeView& attribute : transform.attributes_parsed) {
                // attribute.type / tv_format / value
            }
        }
    }
}
```

`MessageView` 中的 `span` 只在输入缓冲区存活期间有效；网关应保持报文缓冲区直到解码结果
消费完毕。对 TCP/字节流中的连续 IKE 帧，使用 `decode_next_frame` 按 IKE 长度字段切帧。

分片重组：

```cpp
FragmentLimits limits; // 可调整总片数、单组/会话/全局字节和 TTL
FragmentReassembler reassembler(limits);

FragmentOutput output;
Error error = reassembler.submit(
    FragmentGroupKey{initiator_spi, responder_spi, message_id, flags},
    fragment_number, total_fragments, chunk, output);

if (output.complete) {
    const std::vector<Byte>& original = output.completed->merged;
}
```

多会话隔离：

```cpp
FragmentSessionRegistry registry(FragmentLimits{}, /*global_budget_bytes=*/64ULL << 20);
auto session = registry.session("tunnel-peer-42");
session->submit(key, number, total, chunk, output);
```

编码侧使用 `MessageEncoder` 与 `SaPayloadBuilder`，完整往返示例见
`examples/basic_usage.cpp`；回归覆盖见 `tests/test_ikev2.cpp` 与
`tests/fuzz_regression.cpp`。

## 目录

- `include/ikev2/core.hpp`：错误码、大端读写与基础类型。
- `include/ikev2/codec.hpp`：IKE 头、载荷链、SA/Proposal/Transform/Attribute 解析。
- `include/ikev2/encoder.hpp`：流式报文与 SA 构造器。
- `include/ikev2/fragment.hpp`：SKF 解析、配额重组器、会话注册表和报文接收器。
- `include/ikev2/ikev2.hpp`：统一入口。
- `tests/`：严格断言测试与确定性畸形模糊回归。
- `benchmarks/bench_decode.cpp`：单核链式解码吞吐基准。
- `examples/basic_usage.cpp`：可嵌入用法示例。
