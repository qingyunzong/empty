# tacacspp

可嵌入的 C++20 TACACS+（RFC 8907）流式编解码与会话序列校验库，面向集中 AAA
审计网关。零外部依赖（内建 RFC 1321 MD5），无动态分配的热路径回调，所有字节
访问均带边界检查。

## 能力

- 流式解码：接受任意 TCP 分片，整块、随机分块、逐字节喂入结果完全一致。
- 固定头严格校验：版本号必须为 12，类型限 1/2/3，`seq_no` 限 1..254，
  未定义标志位拒绝。
- 会话状态机：以 `session_id` 为键，支持单连接多路复用；校验奇偶方向、
  逐包 +2 递进、会话内版本与加密标志稳定性、single-connect 仅首包携带、
  同 ID 重启检测；LRU 容量上限防止无界增长。
- 载荷长度闭合：认证/授权/计费 7 种报文的所有 u16 长度前缀字段与参数数组
  必须恰好闭合 over body，越界即返回 `LengthMismatch`，绝不越界读取。
- 加解密：RFC 8907 第 3.7 节 MD5 伪随机填充 XOR，对称处理混淆/解混淆；
  加密报文缺密钥返回 `NoSharedSecret`，未加密标志与会话状态联动校验。
- 枚举校验：对非连续状态值（如 `FOLLOW=0x21`）按精确集合成员判断。
- 并发：实例间无共享状态，多解码器可在多核上独立运行。

## 快速使用

```cpp
#include "tacacspp/tacacspp.h"
using namespace tacacspp;

Config cfg;
cfg.role = Role::Client;
cfg.shared_secret = "shared-secret";

StreamDecoder decoder(cfg);
// chunk 可以是任意 TCP 分片；回调中的 PacketView 仅在回调期间有效。
FeedResult r = decoder.feed(std::span<const std::uint8_t>(chunk),
                            [](const PacketView& p) {
                              // p.header / p.kind / p.user / p.args ...
                            });
if (r.error != Error::Ok) { /* to_string(r.error)，需 reset() 后继续 */ }
```

编码：

```cpp
AuthRequestBody body{ /* action, priv_lvl, user, port, ... */ };
auto packet = encode_auth_request(
    make_header(PacketType::Authentication, session_id, 1), body, "secret");
```

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/tacacspp_bench           # 单核吞吐基准

cmake -S . -B build-asan -DTACACSPP_ASAN=ON
cmake --build build-asan -j      # AddressSanitizer + UBSan

cmake -S . -B build-fuzz         # 独立模糊驱动（无 libFuzzer 依赖）
./build-fuzz/tacacspp_fuzz [corpus files...]
```

## 安全设计要点

- 所有字段读取经 `read_u8/read_u16/read_field`，先验证 `offset+len <= size`
  再构造 `span`，不存在裸指针算术越界。
- 会话状态仅在完整帧到达后变更，避免分片头部被重复校验。
- 超大 `body length` 在分配/拷贝前按 `Config::max_body` 拒绝。
- 解码缓冲区采用带偏移的线性缓冲并周期性 compact，无内存池越界风险。

## 性能

在本机 GCC 15、Release、单线程基准（小认证请求流）下约 160 万报文/秒，
高于 50 万报文/秒的设计目标；具体数值随报文大小与硬件变化。
