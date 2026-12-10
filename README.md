工业控制安全网关解析 Modbus TCP ADU 字节流时，7 字节 MBAP 头部协议标识非零或长度字段越出合法范围、读写多寄存器功能码中请求寄存器数量与后续字节数矛盾、以及异常响应码（`0x80 | func`）长度错位，在粘包与半包到达下极易触发切片越界。请交付可导入的 Go Modbus TCP 流式分帧与全功能码编解码包，确保并发安全与畸形输入零恐慌，单核每秒处理 65 万条以上帧。

## `modbustcp` 包

```go
import "prescreen.local/ps-d45bdee130/modbustcp"

framer := modbustcp.NewFramer()
frames, err := framer.Feed(tcpReadBytes)
if err != nil {
    // 当前连接的字节流已失去帧边界；可记录日志并调用 framer.Reset()。
    return err
}

for _, frame := range frames {
    request, err := modbustcp.UnmarshalPDU(frame.PDUBytes(), modbustcp.Request)
    if err != nil {
        continue
    }
    switch value := request.(type) {
    case modbustcp.ReadHoldingRegistersRequest:
        _ = value
    case modbustcp.WriteMultipleRegistersRequest:
        _ = value
    }
}
```

能力与边界：

- 支持半包、粘包、`bufio.Scanner` 分帧以及无状态 `SplitADU`。
- 校验 MBAP `ProtocolID=0`、长度范围、完整帧边界与最大 261 字节 ADU。
- 覆盖标准功能码 `0x01`–`0x08`、`0x0B`、`0x0C`、`0x0F`–`0x11`、`0x14`–`0x18`、`0x2B`。
- 严格校验异常响应、位/寄存器数量、`Byte Count`、FIFO 与文件记录嵌套长度。
- `Framer` 使用互斥锁保护；全部解码路径先检查长度再访问字节。

验证命令：

```sh
go test ./...
go test -race ./...
go test ./... -fuzz FuzzFramerNoPanic -fuzztime=10s
go test ./... -run '^$' -bench . -benchmem
```
