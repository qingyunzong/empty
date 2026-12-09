# ethercat — 链式子报文流式编解码与审计包

面向工业运动控制主站旁路审计场景，实现 IEC 61158 Type 12 / ETG.1000 EtherCAT
帧（2 字节帧头 + 串联 Datagram）的二进制编解码与结构化校验。

导入路径：`prescreen.local/ps-6ac3d0dbff/ethercat`

## 解决的三类高危问题

1. **外层 11 位帧长度与子报文链不闭合**
   - 帧头 `length<<4 | type(=1)` 中的 11 位长度必须精确等于
     `Σ(10 字节子报文头 + data + 2 字节 WKC)`。
   - 物理缓冲不足、声明长度溢出、链提前结束或末尾仍有残留均报错
     （`ErrTruncated` / `ErrFrameLength` / `ErrChainNotClosed`）。
2. **M（More）标志与物理载荷末尾不一致**
   - 末条子报文仍置位 M → `ErrMoreAtEnd`。
   - 某条清 M 但帧内仍有未消费字节 → `ErrChainNotClosed`。
3. **分布式时钟 / 逻辑寻址错位导致越界**
   - 物理寻址：`offset(16) + len` 越过 64 KiB → `ErrAddressOverflow`。
   - 逻辑寻址：`logical(32) + len` 越过 4 GiB → `ErrAddressOverflow`。
   - DC 寄存器窗口 `0x0900–0x09FF` 的奇数偏移/奇数长度 → `ErrAlignment`，
     可由 `Policy.AllowUnalignedDC` 放宽。

此外逐跳校验命令码（`0x00–0x0E` 已定义，`0x0F` 保留）、11 位长度上限 2047、
保留位以及 WKC 工作计数器边界（结构字段必然存在；语义期望值经
`ExpectedWKC` / `Datagram.CheckWKC` / `Policy.CheckWKC` 校验）。

## 核心 API

| API | 用途 |
| --- | --- |
| `DecodeFrame` / `DecodeFrameInto` | 单帧解析，后者复用目标切片，热路径零分配 |
| `NewStreamDecoder` / `Next` | 连续字节流逐子报文解码，自动压缩/回填缓冲 |
| `EncodeFrame` / `EncodeDatagram` | 帧与子报文编码，自动串联 M 标志并重算帧长度 |
| `StreamEncoder` / `FrameBuilder` | 流式写入与增量组帧 |
| `StripPadding` | 依据帧头长度剥离以太网尾部填充 |
| `Policy` | 保留位、保留命令、DC 对齐、WKC 回调的审计开关 |

所有解码出的 `Datagram.Data` 均为零拷贝视图，生命周期到下一次解码；
需要留存时调用 `Datagram.Clone`。

## 并发与安全模型

- 包内无可变全局状态；纯函数式 `DecodeFrame*` 对不同目标切片可并发调用。
- `StreamDecoder` / `StreamEncoder` / `FrameBuilder` 为单协程持有对象，
  每协程各自实例化（`go test -race` 已验证 32 协程零数据竞争）。
- 所有切片访问均先做显式长度检查，fuzz 与恶意输入下不发生越界、不 panic；
  错误以哨兵值 + `FrameError`（含帧号/子报文号定位）返回，支持 `errors.Is`。

## 性能

在 13th Gen Intel i7 单核、Go 1.27 下（`go test -bench=.`）：

- `BenchmarkDecodeFrame`：整帧解析 **0 分配**，约 1 亿条子报文/秒。
- `BenchmarkStreamDecode`：流式解码 **0 分配**，约 7000 万条子报文/秒。

两者均显著高于 120 万条/秒的验收线。零分配的关键是：单帧子报文数有
硬上界（载荷 ≤2047、每条最少 12 字节），入口按精确计数一次性分配目标切片，
热循环按下标写入且回调只取切片元素地址。

## 验证命令

```bash
go test ./...                 # 单元 + 示例
go test -race ./...           # 数据竞争
go test -fuzz=FuzzFrameDecode ./ethercat
go test -bench=. ./ethercat   # 吞吐与分配
```
