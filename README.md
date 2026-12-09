车载以太网安全网关解析 SOME/IP 报文及 SOME/IP-SD 服务发现条目流时，32 位 Length 小于 8 字节基础头、协议版本/消息类型枚举非法、Entries 数组与 Options 数组长度相加穿透负载尾部以及越界索引 Option 槽位都会导致越界恐慌。请实现可导入 Go 网关的 SOME/IP 流式编解码核验包，保证任意 TCP 切分输入等价、严格验证所有交叉引用区间且在竞态测试下零竞争、高性能处理。

## someip 包

导入路径：`prescreen.local/ps-02d3d17c87/someip`

- `someip.go`：SOME/IP 基础头严格解析/编码与 TCP 流式 `Decoder`。
- `sd.go`：SOME/IP-SD 条目流（Entries/Options）解析、交叉引用核验与回编码。
- `options.go`：IPv4/IPv6 端点类选项的类型化访问器。

### 安全核验点

- Length 字段必须 ≥ 8，且与实际报文长度精确相等（`uint64` 求和防止 32 位穿透）。
- 协议版本必须为 `0x01`，消息类型、返回码必须命中合法枚举表。
- SD 头部 Flags 保留位必须为零；Entries/Options 长度之和必须精确覆盖负载尾部。
- 每个 Entry 的两段 Option Run 都按半开区间 `[index, index+count)` 核验，空 Run 索引必须为 0，杜绝越界槽位索引。
- 每个 Option 头部先核验长度再切片，任何越界输入返回哨兵错误而非 panic。

### 流式与并发

- `Decoder.Write` 接受任意 TCP 切分（含逐字节），`Next` 在帧不完整时返回 `nil, nil`，核验失败后错误锁存直至 `Reset`。
- 包内无可变全局状态；`Decoder` 为单 goroutine 设计，多个独立 Decoder 可并发使用，`go test -race` 零竞争。
- 解码热路径零分配（基准 `BenchmarkUnmarshal` 0 allocs/op），消息以零拷贝视图返回。

### 验证命令

```
go vet ./...
go test ./...
go test -race ./...
go test -run='^$' -bench=. -benchmem ./someip/
go test -run='^$' -fuzz=FuzzParseSD -fuzztime=10s ./someip/
```
