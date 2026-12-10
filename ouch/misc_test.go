package ouch

import (
	"errors"
	"testing"
)

func TestConfigValidation(t *testing.T) {
	if _, err := NewDecoder(WithMaxBufferedBytes(1)); !errors.Is(err, ErrInvalidConfig) {
		t.Fatalf("tiny buffer must be invalid: %v", err)
	}
	if _, err := NewDecoder(WithMaxTagValueLength(0)); !errors.Is(err, ErrInvalidConfig) {
		t.Fatalf("zero tag length must be invalid: %v", err)
	}
	if _, err := NewDecoder(WithMaxTagValueLength(300)); !errors.Is(err, ErrInvalidConfig) {
		t.Fatalf("oversize tag length must be invalid: %v", err)
	}
}

func TestControlPacketsPassThrough(t *testing.T) {
	var stream []byte
	login, _ := MarshalFrame(PacketLoginRequest, []byte("user1234"))
	end, _ := MarshalFrame(PacketEndOfSession, nil)
	stream = append(stream, login...)
	stream = append(stream, end...)

	d, _ := NewDecoder()
	var kinds []EventKind
	var types []byte
	d.Feed(stream, func(e Event) {
		kinds = append(kinds, e.Kind)
		types = append(types, e.Frame.PacketType)
	})
	if len(kinds) != 2 || kinds[0] != KindFrame || kinds[1] != KindFrame {
		t.Fatalf("control frames should pass through: %+v", kinds)
	}
	if string(types) != string([]byte{PacketLoginRequest, PacketEndOfSession}) {
		t.Fatalf("packet types mismatch: %v", types)
	}
	if d.ConsumedBytes() != int64(len(stream)) {
		t.Fatalf("consumed accounting: %d vs %d", d.ConsumedBytes(), len(stream))
	}
}

func TestNilSinkAndEmptyFeed(t *testing.T) {
	d, _ := NewDecoder()
	hb, _ := MarshalFrame(PacketHeartbeat, nil)
	d.Feed(nil, nil)            // 空切片 + 空回调，不应 panic
	d.Feed(hb, nil)             // nil sink 应被替换为空回调
	if d.BufferedBytes() != 0 { // 心跳已被完整消费
		t.Fatalf("heartbeat should be consumed, carry=%d", d.BufferedBytes())
	}
}

func TestEncodeErrors(t *testing.T) {
	if _, err := MarshalPayload(nil); !errors.Is(err, ErrInvalidField) {
		t.Fatalf("nil message: %v", err)
	}

	// SystemEvent 不允许附录。
	if _, err := MarshalPayload(&SystemEvent{
		Timestamp: 1,
		ExtBlock:  ExtBlock{Extensions: []Extension{{Tag: TagFirm, Value: []byte("X")}}},
	}); !errors.Is(err, ErrInvalidField) {
		t.Fatalf("system event appendage must fail: %v", err)
	}

	// 单个 Value 超过 254 字节。
	big := make([]byte, maxTagValueLength+1)
	if _, err := MarshalPayload(&CancelOrder{
		UserRefNum: 1,
		ExtBlock:   ExtBlock{Extensions: []Extension{{Tag: TagFirm, Value: big}}},
	}); !errors.Is(err, ErrAppendageOverflow) {
		t.Fatalf("oversized value must fail: %v", err)
	}

	// 标签 0 非法。
	if _, err := MarshalPayload(&CancelOrder{
		UserRefNum: 1,
		ExtBlock:   ExtBlock{Extensions: []Extension{{Tag: 0, Value: []byte("X")}}},
	}); !errors.Is(err, ErrAppendageOverflow) {
		t.Fatalf("zero tag must fail: %v", err)
	}

	// Soup 帧载荷超限。
	if _, err := AppendFrame(nil, PacketSequencedData, make([]byte, maxSoupPayload+1)); !errors.Is(err, ErrPayloadTooLarge) {
		t.Fatalf("oversized frame must fail: %v", err)
	}
}

func TestOptionalAppendageOmitted(t *testing.T) {
	// CancelOrder 允许省略附录长度字段：仅 9 字节载荷。
	payload := make([]byte, 9)
	payload[0] = MsgCancelOrder
	wire, _ := MarshalFrame(PacketSequencedData, payload)
	d, _ := NewDecoder(WithDirection(DirInbound))
	events := feedAll(t, d, wire)
	if len(events) != 1 || events[0].Kind != KindMessage {
		t.Fatalf("9-byte cancel without appendage length should decode: %+v", events)
	}
	if _, ok := events[0].Message.(*CancelOrder); !ok {
		t.Fatalf("want CancelOrder, got %T", events[0].Message)
	}

	// 仅 10 字节但不足以承载 2 字节附录长度字段，拒绝。
	bad, _ := MarshalFrame(PacketSequencedData, make([]byte, 10))
	badPayload := make([]byte, 10)
	badPayload[0] = MsgCancelOrder
	bad, _ = MarshalFrame(PacketSequencedData, badPayload)
	if !rejectIs(feedAll(t, mustNew(t), bad), ErrAppendageMissing) {
		t.Fatalf("dangling byte must be rejected")
	}
}

func mustNew(t *testing.T) *Decoder {
	t.Helper()
	d, err := NewDecoder(WithDirection(DirInbound))
	if err != nil {
		t.Fatal(err)
	}
	return d
}

func TestMaxTagValueLengthOption(t *testing.T) {
	d, err := NewDecoder(WithMaxTagValueLength(32))
	if err != nil {
		t.Fatalf("valid option rejected: %v", err)
	}
	if d.maxTagValue != 32 {
		t.Fatalf("maxTagValue not applied: %d", d.maxTagValue)
	}

	// 构造 Value 长度为 40 的元素，超出 32 的配置上界。
	payload, _ := MarshalPayload(&CancelOrder{
		UserRefNum: 1,
		ExtBlock: ExtBlock{Extensions: []Extension{
			{Tag: TagFirm, Value: make([]byte, 40)},
		}},
	})
	wire, _ := MarshalFrame(PacketSequencedData, payload)
	if !rejectIs(feedAll(t, d, wire), ErrAppendageOverflow) {
		t.Fatalf("element value above configured cap must be rejected")
	}
}

func TestGetExtensionMiss(t *testing.T) {
	block := ExtBlock{Extensions: []Extension{{Tag: TagFirm, Value: []byte("X")}}}
	if _, ok := block.GetExtension(TagMinQty); ok {
		t.Fatalf("unexpected tag hit")
	}
	var empty ExtBlock
	if _, ok := empty.GetExtension(TagFirm); ok {
		t.Fatalf("empty block must miss")
	}
}

func TestUnknownDirectionRejectsAll(t *testing.T) {
	// 出站方向遇到入站专属的撤单类型 'X' 应拒绝。
	payload := make([]byte, 9)
	payload[0] = MsgCancelOrder
	wire, _ := MarshalFrame(PacketSequencedData, payload)
	d, _ := NewDecoder(WithDirection(DirOutbound))
	if !rejectIs(feedAll(t, d, wire), ErrUnknownMessageType) {
		t.Fatalf("outbound decoder must reject inbound-only type X")
	}
}
