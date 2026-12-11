// Package rdm 提供 RDM（Remote Device Management，ANSI E1.20 风格）变长帧的
// 流式编解码能力，面向大型场馆控光网关等需要从不可靠字节流中恢复帧的场景。
//
// 线路上的一帧布局如下（字节序均为大端）：
//
//	偏移  长度  字段
//	0     1    Start Code，固定 0xCC
//	1     1    Sub-Start Code，固定 0x01
//	2     6    Destination UID
//	8     6    Source UID
//	14    1    Transaction Number
//	15    1    Port ID / Response Type
//	16    1    Message Count
//	17    2    Sub-Device
//	19    1    Command Class
//	20    2    Parameter ID (PID)
//	22    1    Parameter Data Length (PDL)
//	23    PDL  Parameter Data (PD)
//	末尾   2    16 位无符号累加校验和（对其之前所有字节求和后取低 16 位）
//
// Message Length 定义为不含 2 字节校验和的帧长，因此恒有
// Message Length == 24 + PDL，整帧线路长度 == Message Length + 2。
// Message Length 小于 24（即线路长度小于 26）一律视为畸形帧。
package rdm

import (
	"encoding/binary"
	"errors"
)

// 帧定界与长度常量。
const (
	StartCode    byte = 0xCC
	SubStartCode byte = 0x01

	// MinMessageLen 是不含校验和的最小帧长：2 个起始子码 + 21 字节固定头 + 1 字节 PDL。
	MinMessageLen = 24
	// MaxPDL 是参数数据的最大字节数。
	MaxPDL = 231
	// MaxMessageLen 是不含校验和的最大帧长。
	MaxMessageLen = MinMessageLen + MaxPDL // 255

	checksumLen = 2
	maxFrameLen = MaxMessageLen + checksumLen // 257
)

// 标准 RDM 命令类。
const (
	CommandDiscovery         uint8 = 0x10
	CommandDiscoveryResponse uint8 = 0x11
	CommandGet               uint8 = 0x20
	CommandGetResponse       uint8 = 0x21
	CommandSet               uint8 = 0x30
	CommandSetResponse       uint8 = 0x31
)

// 校验失败时返回的哨兵错误，均可用 errors.Is 判定。
var (
	ErrShortFrame    = errors.New("rdm: frame shorter than 26 bytes (message length < 24)")
	ErrLongFrame     = errors.New("rdm: frame exceeds maximum length 257 bytes")
	ErrStartCode     = errors.New("rdm: invalid start code or sub-start code")
	ErrPDL           = errors.New("rdm: parameter data length exceeds 231")
	ErrLengthClosure = errors.New("rdm: message length does not close with parameter data length")
	ErrChecksum      = errors.New("rdm: 16-bit additive checksum mismatch")
	ErrNilFrame      = errors.New("rdm: nil frame")
	ErrNilDecoder    = errors.New("rdm: decoder is nil")
)

// UID 是 RDM 设备唯一标识，共 6 字节（厂商 ID 2 字节 + 设备 ID 4 字节）。
type UID [6]byte

// Frame 是一帧 RDM 报文的结构化表示。
// ParamData 采用定长数组承载，解析过程零堆分配，有效切片长度由 PDL 决定。
type Frame struct {
	Destination  UID
	Source       UID
	Transaction  uint8
	PortID       uint8
	MessageCount uint8
	SubDevice    uint16
	CommandClass uint8
	ParameterID  uint16
	PDL          uint8
	ParamData    [MaxPDL]byte
}

// Data 返回本帧参数数据的有效切片，底层与 ParamData 共享数组。
func (f *Frame) Data() []byte {
	return f.ParamData[:f.PDL]
}

// Checksum 按 RDM 规则计算 16 位无符号累加校验和：
// 对全部入参字节求和，自然回绕后取低 16 位。
func Checksum(b []byte) uint16 {
	var sum uint32
	for _, c := range b {
		sum += uint32(c)
	}
	return uint16(sum)
}

// ParseFrame 对一块完整的线路字节做全量校验并解析为 Frame。
// 校验顺序：最小长度 → 最大长度 → 起始子码 → PDL 上限 →
// Message Length 与 PDL 闭包 → 16 位累加校验和。
func ParseFrame(b []byte) (Frame, error) {
	if len(b) < MinMessageLen+checksumLen {
		return Frame{}, ErrShortFrame
	}
	if len(b) > maxFrameLen {
		return Frame{}, ErrLongFrame
	}
	if b[0] != StartCode || b[1] != SubStartCode {
		return Frame{}, ErrStartCode
	}
	pdl := int(b[22])
	if pdl > MaxPDL {
		return Frame{}, ErrPDL
	}
	if len(b) != MinMessageLen+pdl+checksumLen {
		return Frame{}, ErrLengthClosure
	}
	got := binary.BigEndian.Uint16(b[len(b)-checksumLen:])
	if want := Checksum(b[:len(b)-checksumLen]); want != got {
		return Frame{}, ErrChecksum
	}

	var f Frame
	copy(f.Destination[:], b[2:8])
	copy(f.Source[:], b[8:14])
	f.Transaction = b[14]
	f.PortID = b[15]
	f.MessageCount = b[16]
	f.SubDevice = binary.BigEndian.Uint16(b[17:19])
	f.CommandClass = b[19]
	f.ParameterID = binary.BigEndian.Uint16(b[20:22])
	f.PDL = b[22]
	copy(f.ParamData[:], b[23:23+pdl])
	return f, nil
}

// AppendFrame 将 Frame 编码后追加到 dst，自动填充起始子码与校验和。
// 传入 nil dst 时会分配新的底层数组；调用方可以复用缓冲区以避免分配。
func AppendFrame(dst []byte, f *Frame) ([]byte, error) {
	if f == nil {
		return nil, ErrNilFrame
	}
	if int(f.PDL) > MaxPDL {
		return nil, ErrPDL
	}

	ml := MinMessageLen + int(f.PDL)
	start := len(dst)
	out := grow(dst, ml+checksumLen)
	buf := out[start:]

	buf[0] = StartCode
	buf[1] = SubStartCode
	copy(buf[2:8], f.Destination[:])
	copy(buf[8:14], f.Source[:])
	buf[14] = f.Transaction
	buf[15] = f.PortID
	buf[16] = f.MessageCount
	binary.BigEndian.PutUint16(buf[17:19], f.SubDevice)
	buf[19] = f.CommandClass
	binary.BigEndian.PutUint16(buf[20:22], f.ParameterID)
	buf[22] = f.PDL
	copy(buf[23:23+f.PDL], f.ParamData[:f.PDL])
	binary.BigEndian.PutUint16(buf[ml:], Checksum(buf[:ml]))
	return out, nil
}

// MarshalFrame 编码一帧并返回新分配的线路字节。
func MarshalFrame(f *Frame) ([]byte, error) {
	return AppendFrame(nil, f)
}

// MarshalBinary 实现 encoding.BinaryMarshaler。
func (f *Frame) MarshalBinary() ([]byte, error) {
	return MarshalFrame(f)
}

// UnmarshalBinary 实现 encoding.BinaryUnmarshaler，校验规则与 ParseFrame 一致。
func (f *Frame) UnmarshalBinary(b []byte) error {
	parsed, err := ParseFrame(b)
	if err != nil {
		return err
	}
	*f = parsed
	return nil
}

// grow 保证 dst 至少还能容纳 n 个字节，语义等价于 slices.Grow（Go 1.22 无此标准库依赖）。
func grow(dst []byte, n int) []byte {
	need := len(dst) + n
	if cap(dst) >= need {
		return dst[:need]
	}
	out := make([]byte, need, need+need/2)
	copy(out, dst)
	return out
}
