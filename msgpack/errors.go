package msgpack

import "errors"

// 单连接解码器允许缓冲的最大字节数（含尚未完成的当前帧与残留字节）。
const MaxBuffer = 128 * 1024

// 允许的最大嵌套深度，防止恶意深层嵌套耗尽栈空间。
const MaxDepth = 128

// 所有对外暴露的错误均为稳定的哨兵错误，调用方可以用 errors.Is 精确判断。
var (
	// ErrTruncated 表示帧在读取过程中被截断（io.Reader 已到 EOF 仍凑不齐一帧）。
	ErrTruncated = errors.New("msgpack: truncated frame, input ended before value completed")

	// ErrLengthOverflow 表示 map/array/str/bin/ext 头声明的长度超过剩余字节。
	ErrLengthOverflow = errors.New("msgpack: declared length overflows remaining bytes")

	// ErrInvalidByte 表示遇到保留或未定义的格式字节（例如 0xc1）。
	ErrInvalidByte = errors.New("msgpack: invalid or reserved format byte")

	// ErrDepthExceeded 表示嵌套深度超过 MaxDepth。
	ErrDepthExceeded = errors.New("msgpack: nesting depth exceeded")

	// ErrInvalidTimestamp 表示 timestamp 扩展类型(-1)的 payload 长度或字段非法。
	ErrInvalidTimestamp = errors.New("msgpack: invalid timestamp ext payload")

	// ErrFrameTooLarge 表示帧无法在 128KiB 工作集内完成，必须拒绝并重置连接。
	ErrFrameTooLarge = errors.New("msgpack: frame exceeds 128KiB per-connection buffer")

	// ErrValueTooLarge 表示待编码值超出 MessagePack 32 位长度字段或缓冲区上限。
	ErrValueTooLarge = errors.New("msgpack: value too large to encode")

	// ErrIncomplete 仅由分块解码器返回：当前数据不足以组成完整帧，需要继续 Feed。
	// 它不是畸形错误，调用方不应据此重置连接。
	ErrIncomplete = errors.New("msgpack: incomplete frame, more bytes required")

	// errShort 是引擎内部信号，绝不允许逃逸到包外。
	errShort = errors.New("msgpack: internal short buffer")
)
