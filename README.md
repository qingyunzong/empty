# Hessian 2.0 安全编解码包

`prescreen.local/ps-a0519c5226/hessian` 是面向跨服务序列化网关的、可直接导入的
Go Hessian 2.0 紧凑类型与对象图编解码实现，重点解决外部恶意载荷导致的网关崩溃问题。

## 能力

- 全类型双向序列化：null/bool/int/long/double/date、UTF-8 字符串、二进制、
  定长与变长列表、带类型/无类型 map、类定义（`C`）与紧凑对象、引用（`Q`）。
- 长字符串与二进制的 64k 分片（Chunk）重组，长度声明按剩余缓冲与配额严格校验。
- 受限深度的对象引用图还原，保留共享引用身份；默认拒绝自指环路，可通过
  `Config.AllowCycles` 显式放行且不会无限递归。
- 越界引用、前向引用、非法类定义索引一律返回哨兵错误，绝不触发切片恐慌。
- 深度、字符串/二进制大小、集合元素数、引用槽位数、类定义数全部可配额限制。
- 无任何可变全局状态；独立 Encoder/Decoder 可被多协程并发使用，`-race` 干净。

## 快速开始

```go
import "prescreen.local/ps-a0519c5226/hessian"

data, err := hessian.Marshal(value)          // 编码
v, err    := hessian.Unmarshal(data)          // 通用 any 解码

// 数值密集型网关流量使用零装箱快速路径
fv, err   := hessian.UnmarshalValues(data)    // *light* hessian.Value
longs     := fv.LongList()                    // []int64，无 GC 写屏障
```

带策略的解码：

```go
cfg := hessian.Config{
    Limits:       hessian.Limits{MaxDepth: 200, MaxString: 4 << 20},
    AllowCycles:  false, // 默认即拒绝环路
}
v, err := hessian.NewDecoderWithConfig(data, cfg).Decode()
```

## 安全错误哨兵

`ErrTruncated`、`ErrInvalidTag`、`ErrInvalidUTF8`、`ErrRefOutOfRange`、
`ErrClassOutOfRange`、`ErrCircularGraph`、`ErrDepthExceeded`、`ErrSizeLimit`、
`ErrBadLength`、`ErrTrailingData`、`ErrUnsupportedValue`。

## 验证

```bash
go test ./...                                   # 单元/互操作/恶意载荷测试
go test -race ./...                             # 并发竞态
go test -run='^$' -fuzz=FuzzDecode .           # 模糊测试（零恐慌）
GOMAXPROCS=1 go test -run='^$' -bench=. ./hessian
```

单核解析内核实测吞吐（i7-1360P，Go 1.27）：

- 密集 long/int 标量列表（快速路径）：约 0.7–1.3 GB/s
- 大块二进制重组：约 0.9–1.3 GB/s
- 通用对象/map（受 Go map 与接口装箱固有成本约束）：见基准输出
