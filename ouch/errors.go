package ouch

import "errors"

// 本包所有可预期的解析/编码失败均以哨兵错误的形式返回，绝不触发 panic。
// 调用方可以使用 errors.Is 对具体错误类别进行判定。
var (
	// ErrZeroFrame 表示 SoupBinTCP 外层长度字段为 0，属于非法帧。
	ErrZeroFrame = errors.New("ouch: soup frame length is zero")
	// ErrFrameTooLarge 表示外层声明的帧长超过了解码器允许的单帧/缓冲上界。
	ErrFrameTooLarge = errors.New("ouch: soup frame length exceeds configured limit")
	// ErrUnknownPacketType 表示 SoupBinTCP 包类型字节不在受支持的集合内。
	ErrUnknownPacketType = errors.New("ouch: unknown soup packet type")
	// ErrUnknownMessageType 表示 OUCH 报单类型码在当前解码方向上未注册。
	ErrUnknownMessageType = errors.New("ouch: unknown ouch message type")
	// ErrPayloadTooShort 表示外层载荷短于该报单类型的最小定长尺寸。
	ErrPayloadTooShort = errors.New("ouch: payload shorter than message minimum size")
	// ErrAppendageMissing 表示定长字段结束后既没有附录长度字段，也没有正常结束。
	ErrAppendageMissing = errors.New("ouch: appendage length field missing")
	// ErrAppendageLengthMismatch 表示声明的附录长度与实际残余字节不一致（越界或未对齐残余）。
	ErrAppendageLengthMismatch = errors.New("ouch: declared appendage length mismatches remaining bytes")
	// ErrAppendageTruncated 表示某个 TagValue 元素声明的长度超出附录边界（截断）。
	ErrAppendageTruncated = errors.New("ouch: tag value element truncated")
	// ErrAppendageOverflow 表示 TagValue 元素的长度字段无法在单字节范围内表示（长度溢出）。
	ErrAppendageOverflow = errors.New("ouch: tag value element length overflow")
	// ErrDuplicateTag 表示同一报单内出现了重复的附录标签。
	ErrDuplicateTag = errors.New("ouch: duplicate appendage tag")
	// ErrInvalidConfig 表示解码器配置参数非法（如缓冲上界过小）。
	ErrInvalidConfig = errors.New("ouch: invalid decoder configuration")
	// ErrPayloadTooLarge 表示编码后的 OUCH 载荷超出 SoupBinTCP 16 位长度字段的承载范围。
	ErrPayloadTooLarge = errors.New("ouch: encoded payload exceeds soup frame capacity")
	// ErrInvalidField 表示编码阶段结构体字段不满足线格式约束。
	ErrInvalidField = errors.New("ouch: invalid message field")
)
