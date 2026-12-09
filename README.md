# SPICE streaming codec

This repository contains the importable Go package `spicestream` and a small
single-core benchmark command for bounded SPICE `SpiceDataHeader` and compact
`SpiceMiniDataHeader` TCP frame parsing.

Key guarantees and entry points:

- Package: `spicestream/`
- Streaming reader: `spicestream.NewFullReader` and `spicestream.NewMiniReader`
- Safe sub-list validation: `spicestream.DecodeSubList`
- Encoding: `spicestream.EncodeFrame`, `spicestream.AppendFrame`, `spicestream.Writer`
- Benchmark: `go run ./cmd/spicebench -frames=350000`
- Tests and race detector: `go test ./...` and `go test -race ./...`

See `spicestream/README.md` for integration examples and protocol boundary
details.

## Original requirement

云桌面传输安全代理在 TCP 分片流上解析 SPICE 协议 SpiceDataHeader 与紧凑 Mini-Header 虚拟通道帧时，sub_list 指针指向头部外侧或自指成环、消息尺寸声明诱导超大预分配以及通道类型与消息码失配常导致内存耗尽或崩溃。请提供可导入 Go 代理的流式编解码包，确保任意字节切分等价、单帧缓冲上限不超过 16 兆字节、并发读取零数据竞争且单核吞吐不低于每秒 35 万帧。
