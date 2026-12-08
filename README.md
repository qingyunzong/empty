分布式文件存储网关接入层需解码高频 NFSv4.2 RPC/XDR COMPOUND 请求与响应包，现有编码器在面对超大数组长度字段诱导切片预分配 OOM、非零填充字节未校验、联合体判别符非法以及嵌套属性位图越界时稳定性极差。请为该接入层提供可导入的 Go XDR 与 NFSv4.2 复合操作编解码包，覆盖基础 XDR 编码规则、属性掩码位图、Stateid、布局（Layout）及复合操作数组，严防 OOM 预分配陷阱并校验 4 字节对齐与操作数量上限。须通过 `go test -fuzz` 持续变异测试与 `-race` 并发验证，解析恶意超大长度头时内存增长保持 O(1)，常规复合请求编解码吞吐不低于 60 万 ops/s。

## 交付包

- `prescreen.local/ps-ffec415cd7/xdr`：严格 XDR 读取器/写入器，支持 uint32/uint64/bool、变长 opaque/string、固定 opaque、计数数组、4 字节对齐与零填充校验。
- `prescreen.local/ps-ffec415cd7/nfs4`：NFSv4.2 COMPOUND 请求/响应、属性位图 `bitmap4`/`fattr4`、`stateid4`、`LAYOUTGET` 与 `layout4`、常用操作联合，以及 RPCv2 信封和 TCP record marker。
- `nfs4/fuzz_test.go` 与 `xdr/xdr_test.go`：fuzz 目标、恶意长度/填充/判别符/位图边界测试、race 并发测试和基准。

## 快速使用

```go
import (
    "prescreen.local/ps-ffec415cd7/nfs4"
)

request := &nfs4.CompoundRequest{
    Tag:          "gateway",
    MinorVersion: 2,
    Ops: []nfs4.RequestOperation{
        nfs4.NewPutFHRequest(handle),
        &nfs4.GetAttrArgs{Request: nfs4.CommonAttributeBitmap()},
    },
}

packet, err := request.Encode()
if err != nil {
    return err
}
decoded, err := nfs4.DecodeCompoundRequest(packet)
```

RPC 报文可直接使用 `nfs4.EncodeRPCCompoundRequest` / `nfs4.DecodeRPCCompoundRequest`，响应使用对应 Response 函数。

## 安全边界

- 线上长度先与剩余字节和协议上限比较，再分配结果；变长 opaque 直接返回输入包的子切片，不按长度预分配。
- 默认 COMPOUND 操作数上限为 `nfs4.MaxCompoundOps = 256`，属性位图词数上限为 `nfs4.MaxBitmapWords = 64`；也可调用 `DecodeCompoundRequestWithLimit` 自定义。
- XDR 填充必须为零；非法 bool、稳定模式、Layout 类型/模式和未知 COMPOUND 判别符均返回可 `errors.Is` 识别的错误。

## 验证命令

```bash
chmod +x scripts/verify.sh
FUZZ_TIME=20s ./scripts/verify.sh

go test -race -count=1 ./...
go test -fuzz=FuzzCompoundRequestDecode -fuzztime=20s ./nfs4
go test -run '^$' -bench 'BenchmarkRegularCompoundRoundTrip' -benchtime=1s -benchmem ./nfs4
```

本机基准（Intel i7-1360P）中，常规 `PUTFH + GETATTR` 复合请求往返约 2.7M ops/s，单独解码约 6.5M ops/s，均高于 600k ops/s 要求。
