package xtf

import "errors"

// 哨兵错误：所有畸形输入都以这些错误为根，可用 errors.Is 判定。
var (
	// ErrBadFileMagic 文件头不是 XTF 文件（前 8 字节不是 "XTF_FILE"）。
	ErrBadFileMagic = errors.New("xtf: bad file header magic (want XTF_FILE)")
	// ErrShortFileHeader 文件头不足 FileHeaderSize 字节。
	ErrShortFileHeader = errors.New("xtf: truncated file header")
	// ErrBadPacketMagic 包魔数不是 0xFACE（含错位、被污染的同步字）。
	ErrBadPacketMagic = errors.New("xtf: bad packet magic (want 0xFACE)")
	// ErrRecordTooShort NumBytesThisRecord 小于该包类型的最小头长。
	ErrRecordTooShort = errors.New("xtf: NumBytesThisRecord smaller than header size")
	// ErrRecordTooLarge 记录长度超过单流缓冲上限（防止内存暴涨）。
	ErrRecordTooLarge = errors.New("xtf: record exceeds maximum record size")
	// ErrChannelOverflow 通道数/通道头/采样载荷的整数运算溢出。
	ErrChannelOverflow = errors.New("xtf: channel payload size overflow")
	// ErrBadChannelCount NumChansToFollow 为 0 或超过通道数上限。
	ErrBadChannelCount = errors.New("xtf: invalid number of channels")
	// ErrSamplesNotAligned 采样载荷字节数不能被每样本字节数整除。
	ErrSamplesNotAligned = errors.New("xtf: sample bytes not aligned to sample format")
	// ErrTrailingBytes 记录在完整通道载荷之外仍有无法解释的多余字节。
	ErrTrailingBytes = errors.New("xtf: trailing bytes inside record")
	// ErrUnexpectedEOF 流在记录中途结束（截断）。
	ErrUnexpectedEOF = errors.New("xtf: unexpected EOF inside record")
	// ErrNoProgress 输入流持续无法产出任何字节或完整记录。
	ErrNoProgress = errors.New("xtf: no progress reading stream")
	// ErrInvalidArgument 编码参数非法。
	ErrInvalidArgument = errors.New("xtf: invalid argument")
)
