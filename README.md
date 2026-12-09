数字合成调度后端读取外部提交的分轨二进制事件流时，刻意缺失状态字节却依赖隐式延续的非法指令、逾越四字节限度的变长延时码及宣称载荷超出当前轨道物理结尾的扩展事件常引起越界切片恐慌。请开发可导入的 Go 轨道边界守卫、有状态分片扫描解析与异常事件重对齐拦截包，在高并发畸形样本模糊测试配合竞态检测器扫描下零异常、准确报告越界细节。

## trackscan

`trackscan` 是可导入的防御式解析包（导入路径
`prescreen.local/ps-3343013a78/trackscan`），由四层组成：

- `Guard`（`trackscan/guard.go`）：轨道物理边界守卫，所有字节读取都经
  `Fits`/`Slice`/`Byte` 校验，带整数溢出保护，杜绝越界切片恐慌。
- `Scanner`（`trackscan/scanner.go`）：单轨有状态分片扫描器，支持任意大小
  `Feed` 分片、隐式 running status、VLQ 延时码与扩展事件；畸形输入只产生
  结构化 `Violation` 并自动重对齐，绝不 panic（另有 `recover` 兜底）。
- `Interceptor` / `Recorder`（`trackscan/interceptor.go`）：异常事件重对齐
  拦截接口与线程安全记录器，配合 `ScannerPool` 支撑高并发复用。
- `StreamScanner` / `Parse`（`trackscan/stream.go`）：`DSTS` 多轨容器的
  增量解析与一次性入口。

### 违例类型与越界细节

`Violation` 携带轨道 ID、轨道内绝对偏移、 offending byte、声明长度与物理
可用字节数，覆盖：

- `CodeImplicitStatus`：无 running status 却出现数据字节的非法隐式延续；
- `CodeVLQTooLong`：VLQ 超过四字节，定位到第五个延续字节的偏移；
- `CodePayloadOverflow`：扩展事件声明载荷越过轨道物理结尾，报告
  `Declared` 与 `Available` 的边界算术；
- 另有未知状态、截断、EOT 后尾数据、容器帧错误与缓冲上限等违例。

### 用法

```go
import "prescreen.local/ps-3343013a78/trackscan"

// 一次性解析整条容器
events, violations := trackscan.Parse(stream)

// 分片增量解析单轨（physicalLen 为容器声明的精确物理长度）
sc := trackscan.NewScanner(trackID, physicalLen)
for _, chunk := range chunks {
    if err := sc.Feed(chunk); errors.Is(err, trackscan.ErrDone) {
        break
    }
}
_ = sc.Feed(nil) // 结束刷新，残留半截事件会报 CodeTruncatedInput
for _, v := range sc.Violations() {
    log.Printf("track=%d offset=%d declared=%d available=%d",
        v.TrackID, v.Offset, v.Declared, v.Available)
}

// 高并发下每个 goroutine 独占 Scanner，或使用对象池
pool := trackscan.NewScannerPool(trackID, physicalLen,
    trackscan.WithInterceptor(sharedRecorder))
```

### 验证

- `go test ./...`：单元测试与确定性分片等价性测试；
- `go test -race -count=2 ./...`：64 goroutine × 200 轮畸形样本并发扫描；
- `go test -fuzz=FuzzScanner` / `-fuzz=FuzzStream`：含 `-race` 的模糊测试，
  单目标 50 万次以上执行零异常。
