package ouch

import (
	"errors"
	"testing"
)

func rejectEventAt(events []Event) (int64, error, bool) {
	for _, e := range events {
		if e.Kind == KindReject {
			return e.Reject.Offset, e.Reject.Err, true
		}
	}
	return 0, nil, false
}

func TestUnknownPacketAndMessageType(t *testing.T) {
	// 外层声明 2 字节载荷，包类型 '?' 非法。
	wire := []byte{0, 3, '?', 0xAA, 0xBB}
	d, _ := NewDecoder()
	events := feedAll(t, d, wire)
	off, err, ok := rejectEventAt(events)
	if !ok || !errors.Is(err, ErrUnknownPacketType) || off != 0 {
		t.Fatalf("want unknown packet at 0, got ok=%v err=%v off=%d", ok, err, off)
	}

	// 合法数据包但 OUCH 类型码 'Z' 非法，拒绝后下一帧仍能正确解析。
	bad, _ := MarshalFrame(PacketSequencedData, []byte{'Z'})
	good, _ := MarshalFrame(PacketHeartbeat, nil)
	d2, _ := NewDecoder()
	events = feedAll(t, d2, append(bad, good...))
	if len(events) != 2 {
		t.Fatalf("want reject+heartbeat, got %d", len(events))
	}
	if events[0].Kind != KindReject || !errors.Is(events[0].Reject.Err, ErrUnknownMessageType) {
		t.Fatalf("first event should be unknown message reject, got %+v", events[0])
	}
	if events[1].Kind != KindFrame || events[1].Frame.PacketType != PacketHeartbeat {
		t.Fatalf("second event should be heartbeat, got %+v", events[1])
	}
	if events[1].Reject != nil || events[0].Reject.Offset != 0 {
		t.Fatalf("offset accounting wrong: %+v", events[0].Reject)
	}
}

func TestLengthVsMinimumSize(t *testing.T) {
	// EnterOrder 基准 34 字节；构造仅 10 字节载荷，触发最小尺寸拒绝。
	payload := make([]byte, 10)
	payload[0] = MsgEnterOrder
	wire, _ := MarshalFrame(PacketSequencedData, payload)
	d, _ := NewDecoder(WithDirection(DirInbound))
	events := feedAll(t, d, wire)
	if !rejectIs(events, ErrPayloadTooShort) {
		t.Fatalf("want payload too short, got %+v", events)
	}
}

func TestUnalignedResidual(t *testing.T) {
	// SystemEvent 不允许附录；构造 11 字节载荷（多 1 字节残余）。
	payload := make([]byte, 11)
	payload[0] = MsgSystemEvent
	wire, _ := MarshalFrame(PacketSequencedData, payload)
	d, _ := NewDecoder(WithDirection(DirOutbound))
	events := feedAll(t, d, wire)
	if !rejectIs(events, ErrAppendageLengthMismatch) {
		t.Fatalf("want residual mismatch, got %+v", events)
	}
}

func TestZeroLengthFrame(t *testing.T) {
	// 长度字段为 0，随后紧跟一个合法心跳，验证扫描恢复与偏移。
	wire := []byte{0, 0}
	hb, _ := MarshalFrame(PacketHeartbeat, nil)
	wire = append(wire, hb...)
	d, _ := NewDecoder()
	events := feedAll(t, d, wire)
	if len(events) != 2 {
		t.Fatalf("want zero-frame reject + heartbeat, got %d", len(events))
	}
	if !errors.Is(events[0].Reject.Err, ErrZeroFrame) || events[0].Reject.Offset != 0 {
		t.Fatalf("zero frame reject wrong: %+v", events[0])
	}
	if events[1].Kind != KindFrame {
		t.Fatalf("heartbeat lost after zero frame")
	}
}

func TestFrameTooLargeAndDrain(t *testing.T) {
	smallMax := 64
	d, err := NewDecoder(WithMaxBufferedBytes(smallMax))
	if err != nil {
		t.Fatalf("config: %v", err)
	}
	// 构造一个声明 200 字节但内容为垃圾的超大帧，再接心跳。
	declared := 200
	wire := []byte{byte(declared >> 8), byte(declared), PacketSequencedData}
	garbage := make([]byte, declared-1)
	for i := range garbage {
		garbage[i] = byte(i)
	}
	hb, _ := MarshalFrame(PacketHeartbeat, nil)
	wire = append(wire, garbage...)
	wire = append(wire, hb...)

	var events []Event
	// 分两次喂入：第一段制造跨调用排空，第二段在排空结束后同 chunk 携带心跳，
	// 验证解码器能够在丢弃超大帧后自动重新对齐并恢复解析。
	d.Feed(wire[:50], func(e Event) { events = append(events, e) })
	d.Feed(wire[50:], func(e Event) { events = append(events, e) })

	if len(events) != 2 {
		t.Fatalf("want oversize reject + heartbeat, got %d events", len(events))
	}
	if !errors.Is(events[0].Reject.Err, ErrFrameTooLarge) || events[0].Reject.Offset != 0 {
		t.Fatalf("oversize reject wrong: %+v", events[0])
	}
	if events[1].Frame.PacketType != PacketHeartbeat {
		t.Fatalf("heartbeat not recovered after drain")
	}
	if d.BufferedBytes() != 0 {
		t.Fatalf("carry should be empty after drain, got %d", d.BufferedBytes())
	}
}

func TestHeartbeatWithPayloadRejected(t *testing.T) {
	wire, _ := MarshalFrame(PacketHeartbeat, []byte{1, 2})
	d, _ := NewDecoder()
	events := feedAll(t, d, wire)
	if !rejectIs(events, ErrAppendageLengthMismatch) {
		t.Fatalf("heartbeat must not carry payload, got %+v", events)
	}
}
