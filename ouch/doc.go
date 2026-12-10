// Package ouch 实现 NASDAQ OUCH 5.0 交易报文在 SoupBinTCP 封装下的流式编解码，
// 面向低延迟证券报单网关的旁路审计场景。
//
// 线格式概览
//
// SoupBinTCP 帧以 2 字节大端长度字段起始（计数包含其后的包类型字节），
// 紧随 1 字节包类型与可选载荷。有序/无序数据包（'S'/'U'）的载荷恰为一条
// OUCH 5.0 报文，心跳帧（'H'）不含载荷。
//
// OUCH 5.0 报文以 1 字节类型码起始，随后是定长字段，可选地携带
// “AppendageLength(2) + Optional Appendage” 尾段。附录由若干 TagValue
// 元素拼接而成，每个元素为 Length(1) + OptionTag(1) + OptionValue(Length-1)，
// 因此单个元素的 Value 最长为 254 字节。
//
// 安全保证
//
// 解码器对所有畸形输入（非法包类型/报单类型、长度越界、最小尺寸不足、
// 附录长度溢出或截断、重复标签、未对齐残余字节）都返回确定性的拒绝事件，
// 绝不发生数组越界或 panic，并且会自动重新对齐到下一帧边界。
// 拒绝位置是帧首字节在整条字节流中的绝对偏移，与喂入分片方式无关：
// 整段、随机分片或逐字节喂入都会得到完全一致的事件序列与拒绝位置。
//
// 内存与并发
//
// 单个 Decoder 的半包缓存严格受 MaxBufferedBytes 上界约束（默认 4 MiB）。
// Decoder 本身非并发安全；多交易会话应各自持有独立实例并行解码，
// 配合 `go test -race` 验证无数据竞争。
//
// 典型用法
//
//	d, err := ouch.NewDecoder(ouch.WithDirection(ouch.DirInbound))
//	// 每次从 TCP 连接读到一段字节后：
//	d.Feed(segment, func(e ouch.Event) {
//	    switch e.Kind {
//	    case ouch.KindMessage:
//	        // e.Message 为具体报单，例如 *ouch.EnterOrder
//	    case ouch.KindReject:
//	        // 记录 e.Reject.Offset 与 e.Reject.Err
//	    }
//	})
package ouch
