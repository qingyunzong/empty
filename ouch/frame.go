package ouch

// soupHeaderLength 为 SoupBinTCP 帧头长度：2 字节大端长度 + 1 字节包类型。
const soupHeaderLength = 3

// maxSoupPayload 是单帧可承载的最大载荷字节数。
// 长度字段计数包含包类型字节，因此最大值为 65535-1。
const maxSoupPayload = 0xffff - 1

// Frame 是一个完整的 SoupBinTCP 帧。
type Frame struct {
	// PacketType 为 Soup 包类型字节（H/S/U/L 等）。
	PacketType byte
	// Payload 为包类型之后的原始载荷；心跳帧时为 nil。
	Payload []byte
}

// AppendFrame 将一个完整 SoupBinTCP 帧追加到 b 后返回。
// 传入的 payload 不会被该函数修改或长期持有。
func AppendFrame(b []byte, packetType byte, payload []byte) ([]byte, error) {
	if len(payload) > maxSoupPayload {
		return nil, ErrPayloadTooLarge
	}
	frameLen := 1 + len(payload)
	b = append(b, 0, 0, packetType)
	putU16(b[len(b)-3:], uint16(frameLen))
	b = append(b, payload...)
	return b, nil
}

// MarshalFrame 编码一个独立的 SoupBinTCP 帧。
func MarshalFrame(packetType byte, payload []byte) ([]byte, error) {
	return AppendFrame(nil, packetType, payload)
}

// AppendHeartbeat 追加一个心跳帧（长度字段为 1，仅含包类型 'H'）。
// 心跳载荷恒为空，因此不会返回错误。
func AppendHeartbeat(b []byte) ([]byte, error) {
	return AppendFrame(b, PacketHeartbeat, nil)
}

// AppendMessage 将一条 OUCH 报文封装进指定类型（通常是 'S' 或 'U'）的 Soup 帧。
func AppendMessage(b []byte, packetType byte, msg Message) ([]byte, error) {
	payload, err := MarshalPayload(msg)
	if err != nil {
		return nil, err
	}
	return AppendFrame(b, packetType, payload)
}

// MarshalMessage 是 AppendMessage 的零缓冲便捷形式。
func MarshalMessage(packetType byte, msg Message) ([]byte, error) {
	return AppendMessage(nil, packetType, msg)
}
