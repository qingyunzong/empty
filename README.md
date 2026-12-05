# srtp_gateway — 可嵌入的 C++17 SRTP 安全传输层

面向媒体网关的零第三方依赖 SRTP（RFC 3711）库，内置 AES-128-CTR 与
HMAC-SHA1，实现：

- RFC 3711 §4.3.1 / §4.3.3 的 AES-CM 伪随机函数密钥派生（标签 `0x00–0x05`，
  16 字节 Master Key、112 位 Master Salt、48 位包索引、`key_derivation_rate`
  周期轮换）；
- RFC 3711 附录 A 的 48 位包索引推定（`s_l < 32768` / `>= 32768` 两分支、
  `v ∈ {ROC-1, ROC, ROC+1}`，ROC=0 模 2^32 安全回绕）；
- 滑动 64/128 位重放位图，接收顺序为“索引推定 → 位图查重 → HMAC 校验 →
  认证通过后才提交 `(s_l, ROC)` 与位图”；
- 多 MKI 密钥环与动态平滑轮换、SRTCP 31 位序号与 `E` 加密位处理、
  HMAC-SHA1-80/32 标签截断；
- 34 个测试用例覆盖 RFC 3711 附录 B.3 标准向量、附录 A 全部边界、
  `0xFFFF→0x0000` 顺序/乱序回绕、伪造包不污染 ROC、MKI 平滑轮换、
  KDR 自动轮换、SRTCP 金报文等。

代码仅使用 C++17 标准库；AES/SHA-1/HMAC 均为内置实现。构建开启
`-Wall -Wextra -Wconversion -Werror -Wpedantic`，当前在 g++ 15 下
干净构建零警告，ASan+UBSan 下全部测试通过。

## 目录结构

```
include/srtp/
  bytes.hpp          字节视图、大端编解码、常量时间比较、hex
  aes128.hpp         AES-128 块加密 + AES-CTR 异或/密钥流
  sha1.hpp           流式 SHA-1
  hmac_sha1.hpp      HMAC-SHA1
  kdf.hpp            RFC 3711 §4.3.1/§4.3.3 KDF、六组标签、计数器块构造
  index_estimate.hpp 附录 A 纯函数推定 + RocTracker 提交规则
  replay_window.hpp  模板化滑动位图 ReplayWindow<64|128>
  key_ring.hpp       多 MKI 主密钥环、按 epoch 缓存会话密钥
  gateway.hpp        SrtpGateway：RTP/SRTCP protect/unprotect 门面
  srtp.hpp           伞头文件
src/                 上述模块的实现
tests/               自研轻量测试框架 + 4 个测试文件（34 个用例）
examples/srtp_demo.cpp  端到端演示（同时注册为 CTest）
```

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/srtp_tests        # 直接查看 34 个用例明细
./build/srtp_demo          # 端到端演示
```

安装为可嵌入库（头文件 + 静态库 `libsrtp_core.a`）：

```bash
cmake --install build --prefix /opt/srtp
# 下游：target_link_libraries(app PRIVATE srtp_core) 并 include <srtp/srtp.hpp>
```

## 快速使用

```cpp
#include "srtp/srtp.hpp"
using namespace srtp;

KeyRing ring;  // 多个 MKI 可并存，旧 MKI 在轮换后仍可解在途旧包
std::array<uint8_t,16> masterKey = hexDecode("E1F97A0D3E018BE0D64FA32C06DE4139");
std::array<uint8_t,14> masterSalt = hexDecode("0EC675AD498AFEEBB6960B3AABE6");
ring.addKey(/*mki=*/{}, masterKey, masterSalt, /*kdr=*/0);

SrtpConfig cfg;
cfg.tagLength = 10;      // HMAC-SHA1-80；也支持 4（HMAC-SHA1-32）
cfg.replayBits = 128;    // 或 64
SrtpGateway gw(ring, cfg);

// 发送：输入明文 RTP（含 12 字节头与可选 CSRC/扩展），输出 SRTP 报文
std::vector<uint8_t> rtp = buildRtp(...);
std::vector<uint8_t> srtp;
if (gw.protectRtp(ByteView(rtp), srtp) == SrtpStatus::Ok) { send(srtp); }

// 接收：内部完成索引推定、位图查重、HMAC 校验、状态提交与解密
std::vector<uint8_t> plain;
ProtectInfo info;
SrtpStatus status = gw.unprotectRtp(ByteView(srtp), plain, &info);
if (status == SrtpStatus::Ok) { media(plain); }
```

SRTCP 对称使用 `protectRtcp` / `unprotectRtcp`：库自动维护每 SSRC 的
31 位序号、在第 4 字节索引字中置/清 `E` 位，并把 `RTCP 报文 || 索引字`
纳入 HMAC 覆盖。MKI 通过 `ring.addKey(mki, key, salt, kdr)` 注入，
`ring.setActiveMki(...)` 切换发送密钥；接收端按报尾 MKI 后缀自动路由，
未知/篡改 MKI 会导致认证失败且不更新任何状态。

## 关键机制与 RFC 对照

**KDF（§4.3.1/§4.3.3，`src/kdf.cpp`）**

- PRF 输入块构造与 RFC 附录 B.3 走查逐字节一致：
  `x = master_salt XOR right_align(label || (index DIV kdr)[48])`
  （7 字节操作数右对齐到 14 字节 salt 的最后 7 字节），再右补两个
  `0x00` 得到 128 位 AES-CM 初始计数器（即 `x*2^16`）；
- `kdr == 0` 时推导 epoch 固定为 0（附录 B.3 初始推导约定）；
  `kdr > 0` 时 `epoch = floor(i / kdr)`，epoch 变化即自动重派生六组密钥；
- 标签：`0x00/0x01/0x02` 为 SRTP 加密密钥/认证密钥/盐，
  `0x03/0x04/0x05` 为 SRTCP 对应值；认证密钥取 20 字节 HMAC-SHA1 密钥。

**包索引推定（附录 A，`src/index_estimate.cpp`）**

严格实现伪代码（有符号差值判定、`ROC` 模 2^32 运算）：

```text
if (s_l < 32768)
    if (SEQ - s_l > 32768) v = (ROC - 1) mod 2^32
    else                  v = ROC
else
    if (s_l - 32768 > SEQ) v = (ROC + 1) mod 2^32
    else                   v = ROC
return SEQ + v * 65536
```

`ROC=0` 触发 ROC-1 分支时使用无符号模回绕得到 `0xFFFFFFFF`，
索引仍落在 48 位 `0xFFFFFFFFFFFF` 内，无符号下溢/UB。认证通过后按
§3.3.1 规则提交：`v=ROC-1` 不更新；`v=ROC` 仅当 `SEQ>s_l` 更新 `s_l`；
`v=ROC+1` 推进 `ROC=v, s_l=SEQ`。

**接收管线与重放（`src/gateway.cpp`、`include/srtp/replay_window.hpp`）**

- 位图按“年龄”位记录，`top` 为最高已认证索引；前向跳变时整窗移位，
  超出 64/128 位的旧索引判为过旧/重放；
- 先 `ReplayWindow::check` 再 HMAC；HMAC 使用常量时间比较；
  只有认证成功才 `replayAdd` 与 `RocTracker::commit`，因此伪造包
  不可能污染 `(s_l, ROC)` 或位图（有专门测试断言）；
- SRTP 的 HMAC 覆盖 `RTP 头 + 加密载荷`（SEQ 在头中被认证）；
  SRTCP 覆盖 `RTCP 报文 + 4 字节 E/索引字`；MKI 位于加密部分与标签之间、
  不被标签覆盖（与 RFC §3.1 说明一致），篡改 MKI 只会使密钥选择/校验失败。

**AES-CTR 计数器（§4.1.1，`src/kdf.cpp`）**

报文计数器块：

```text
counter = ( session_salt[14] XOR (0x00000000 || SSRC[32] || i[48]) ) || 0x0000
```

随后按完整 128 位大端计数器逐块递增；SRTCP 以 31 位序号零扩展为 48 位 `i`。
该布局已用 RFC 5669 向量与独立 Python/OpenSSL 参照实现交叉验证。

## 测试向量来源

- RFC 3711 附录 B.3 Key Derivation Test Vectors（Master Key
  `E1F97A0D…4139`、Master Salt `0EC675AD…AABE6`）：
  label `0x00 → c61e7a93…a087`、`0x01 → cebe321f…8baa4`、
  `0x02 → 30cbbc08…a9ae1`，以及走查中的完整 AES 输出块；
- 由上述密钥用独立 Python `cryptography` + OpenSSL 生成并双向核对的
  端到端金报文：SRTP RTP（SEQ `0x1234`、SSRC `0xCAFEBABE`，80/32 位标签）
  与 SRTCP（索引字 `0x80000004`，80/32 位标签），C++ 端逐字节复现；
- FIPS-197 AES-128 标准块向量、RFC 2202 HMAC-SHA1 用例、SHA-1 标准向量；
- KDR epoch 非零值（`kdr=1024, epoch=1 → 53870b4b…4138`）经独立参照计算。

## 边界与约定

- 仅实现任务要求的 AES-128（密钥 16 字节）+ HMAC-SHA1；认证标签长度
  支持 10（默认 `SRTP_AES128_CM_HMAC_SHA1_80`）与 4（`..._32`）。
- 每个 `SrtpGateway` 实例非线程安全；典型用法是每媒体线程一个实例
  （或在外层加锁）。`KeyRing` 在报文处理期间不应并发增删密钥。
- 库不做 UDP/RTCP  compound 包拆分、不实现 AES-f8/NULL 加密与
  RFC 4771 ROC-in-tag；这些可在本库之上扩展。
