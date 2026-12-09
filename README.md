智能物联网网关旁路解码 Zigbee Cluster Library（ZCL）帧头与离散属性报告数组及 OTA 固件升级子标签流时，遇到制造商特定位与三字节头/五字节头切换错乱、属性数据类型长度与剩余字节失配以及 OTA 子元素偏移回绕等问题。请实现可导入 Go 网关工程的 ZCL 流式编解码校验包，确保逐字节切分输入等价、严格验证所有离散类型边界与往返一致，经竞态扫描零恐慌。

## `zcl` 流式编解码校验包

导入路径：`prescreen.local/ps-f8f4fbd4af/zcl`，仅依赖 Go 标准库，无外部依赖。

### 覆盖范围

- **帧头（`header.go`）**：按制造商特定位在 3 字节 / 5 字节头之间严格切换；校验帧类型、保留位与制造商代码一致性，截断前缀统一返回 `ErrTruncated`。
- **离散属性报告（`datatype*.go`、`report.go`）**：完整 ZCL 数据类型注册表（布尔、位图、枚举、有/无符号整数、半/单/双精度、字符串、数组/结构体/集合/包及时间、EUI-64、Key128 等），每个值在读取前先核对剩余字节；布尔仅接受 0/1，字符串/复合长度越界即拒绝；`IsDiscrete()` 区分离散与模拟类型。
- **OTA 子标签流（`ota.go`）**：6 字节 `Tag+Length` 头，使用 64 位偏移做溢出检查，回绕返回 `ErrOffsetOverflow`，越界返回 `ErrOffset`，支持前向游标 `SubElementStream`。
- **流式装配（`assembler.go`）**：泛型 `Assembler` 可接受任意分片（逐字节、随机分块或整包），输出单元序列与一次性解码严格一致；纯函数解码器保证可重入。
- **半精度浮点（`float16.go`）**：binary16/binary32 转换，保留 NaN 载荷并实现就近偶舍入与饱和。

### 设计保证

- 所有读取经边界检查，永不越界 panic；输入不足返回可恢复的 `ErrTruncated`。
- 解码→再编码逐字节等价（往返一致），编码侧对 Go 值做种类与取值范围校验。
- 复合类型嵌套深度受限（`maxCompositeDepth`），防止恶意递归。

### 快速上手

```go
import "prescreen.local/ps-f8f4fbd4af/zcl"

// 帧头：制造商位决定 3/5 字节
hdr, consumed, err := zcl.DecodeHeader(frame)

// 离散属性报告数组
reports, err := zcl.DecodeAttributeReports(payload)

// 逐字节流式接入，结果与整包解码完全一致
asm := zcl.NewAssembler(zcl.DecodeFunc[zcl.AttributeReport](zcl.DecodeAttributeReport))
for _, b := range streamBytes {
    units, err := asm.Feed([]byte{b}) // 不完整时内部缓存，不报错
    _, _ = units, err
}

// OTA 子标签游标
cur := zcl.NewSubElementStream(otaBuf)
for {
    sub, err := cur.Next()
    if errors.Is(err, io.EOF) {
        break
    }
    if err != nil { /* 处理结构性错误 */
        break
    }
    _ = sub
}
```

### 验证

- `go test ./...`：单元与往返测试。
- `go test -race ./...`：竞态扫描（含 64 goroutine 并发解码）。
- `go test -fuzz=FuzzReportNoPanic -fuzztime=10s ./...`：模糊测试确认任意输入零 panic。
