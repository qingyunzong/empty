# openssh — 零依赖 OpenSSH 二进制密钥与证书解析验证包

面向堡垒机、统一凭证网关等离线核验场景，仅依赖 Go 标准库，解析
`openssh-key-v1` 私钥封装、OpenSSH 公钥与主机/用户证书。

## 支持的线格式

- 公钥：`ssh-ed25519`、`ssh-rsa`、`ecdsa-sha2-nistp{256,384,521}`、
  `sk-ssh-ed25519@openssh.com`、`sk-ecdsa-sha2-nistp*@openssh.com`
- 证书：上述全部类型对应的 `*-cert-v01@openssh.com`，用户证书（type 1）
  与主机证书（type 2）
- 私钥：未加密的 `openssh-key-v1`（PEM 与裸二进制两种入口），加密容器
  直接拒绝
- 文本行：`authorized_keys` 与 `known_hosts`（含 `@cert-authority` 标记）

## 严格核验项

- 所有长度前缀在取下标前先做边界检查，截断与越界长度一律返回错误
- 任意结构结尾若有冗余字节，返回 `ErrTrailingBytes`
- `mpint` 必须为 RFC 4251 规范编码：拒绝冗余前导 `0x00`/`0xff`，无符号
  字段出现负符号位返回 `ErrNegativeMPInt`
- 私钥两个 `checkint` 必须相等；对齐填充必须是严格递增序列 `1,2,…,n`，
  私钥段长度须为块大小整数倍
- 证书 `critical_options` 与 `extensions` 名称必须严格词法（字节序）升序、
  无重复；扩展值必须为空串；选项内嵌 blob 不得有尾部冗余
- 证书 nonce 固定 32 字节、cert type 仅允许 1/2、reserved 必须为空、
  外层证书类型与内嵌公钥类型必须一致
- RSA 多精度整数限制在 16384 位以内，防止恶意超大整数耗尽内存/CPU

所有畸形输入都以普通 `error` 返回，包内不存在针对不可信数据的 panic 路径。

## 用法

```go
import "prescreen.local/ps-9278330a34/openssh"

cert, err := openssh.ParseCertificate(wireBlob)
if err != nil {
    // 拒绝该凭证
}
if err := cert.Verify(); err != nil {
    // 签名与内嵌 CA 公钥不匹配
}

key, err := openssh.ParsePrivateKeyPEM(pemBytes)
pub, err := openssh.ParsePublicKey(blob)
```

## 验证与性能

- `go test -race ./...` 竞态检测通过
- 四个 fuzz 目标（公钥/证书/私钥/签名）累计数百万次对抗样本零恐慌
- 通过真实 `ssh-keygen` 生成的 ed25519/rsa/ecdsa 密钥与证书交叉验证
- 单核证书解析约 1200 ns/op（≈ 80 万份/秒），超过 35 万份/秒目标；
  纯解析不含密码学签名运算，`Verify` 另计
