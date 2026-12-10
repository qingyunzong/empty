package ouch

// dispatchAt 处理一个已经完整到齐的 Soup 帧（含 2 字节长度字段）。
// frameStart 是该帧首字节在整条字节流中的绝对偏移，用于确定性的拒绝定位。
func (d *Decoder) dispatchAt(frame []byte, frameStart int64, sink func(Event)) {
	packetType := frame[2]
	payload := frame[soupHeaderLength:]

	switch packetType {
	case PacketSequencedData, PacketUnsequenced:
		d.dispatchData(packetType, payload, frameStart, sink)
	case PacketHeartbeat:
		if len(payload) != 0 {
			sink(Event{
				Kind:   KindReject,
				Frame:  Frame{PacketType: packetType, Payload: cloneBytes(payload)},
				Reject: &Reject{Offset: frameStart, FrameLength: 1 + len(payload), Err: ErrAppendageLengthMismatch},
			})
			return
		}
		sink(Event{Kind: KindFrame, Frame: Frame{PacketType: packetType}})
	default:
		if isKnownControlPacket(packetType) {
			sink(Event{Kind: KindFrame, Frame: Frame{PacketType: packetType, Payload: cloneBytes(payload)}})
			return
		}
		sink(Event{
			Kind:   KindReject,
			Frame:  Frame{PacketType: packetType, Payload: cloneBytes(payload)},
			Reject: &Reject{Offset: frameStart, FrameLength: 1 + len(payload), Err: ErrUnknownPacketType},
		})
	}
}

// dispatchData 解析数据包内嵌的 OUCH 报文。
func (d *Decoder) dispatchData(packetType byte, payload []byte, frameStart int64, sink func(Event)) {
	frameCopy := cloneBytes(payload)
	msg, err := parseMessage(d.direction, payload, d.allowedTags, d.maxTagValue)
	if err != nil {
		sink(Event{
			Kind:   KindReject,
			Frame:  Frame{PacketType: packetType, Payload: frameCopy},
			Reject: &Reject{Offset: frameStart, FrameLength: 1 + len(payload), Err: err},
		})
		return
	}
	sink(Event{
		Kind:    KindMessage,
		Frame:   Frame{PacketType: packetType, Payload: frameCopy},
		Message: msg,
	})
}

// isKnownControlPacket 判定非数据、非心跳的 Soup 控制包类型。
func isKnownControlPacket(t byte) bool {
	switch t {
	case PacketLoginRequest, PacketLoginAccepted, PacketLoginRejected,
		PacketEndOfSession, PacketLogoutRequest:
		return true
	default:
		return false
	}
}

// cloneBytes 复制切片，保证事件不持有调用方输入缓冲。
func cloneBytes(p []byte) []byte {
	if len(p) == 0 {
		return nil
	}
	out := make([]byte, len(p))
	copy(out, p)
	return out
}
