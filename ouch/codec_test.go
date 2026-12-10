package ouch

import (
	"bytes"
	"errors"
	"testing"
)

func mustFrame(t *testing.T, packetType byte, msg Message) []byte {
	t.Helper()
	b, err := MarshalMessage(packetType, msg)
	if err != nil {
		t.Fatalf("MarshalMessage: %v", err)
	}
	return b
}

func feedAll(t *testing.T, d *Decoder, data []byte) []Event {
	t.Helper()
	var events []Event
	d.Feed(data, func(e Event) { events = append(events, e) })
	return events
}

func TestInboundRoundTrip(t *testing.T) {
	ext := []Extension{
		{Tag: TagFirm, Value: []byte("ACME")},
		{Tag: TagMinQty, Value: []byte{0, 0, 0, 10}},
	}
	enter := &EnterOrder{
		UserRefNum:     42,
		Side:           byte(SideBuy),
		Quantity:       1000,
		Symbol:         [8]byte{'A', 'A', 'P', 'L'},
		Price:          1234567,
		TimeInForce:    '0',
		Display:        'Y',
		Capacity:       'A',
		ISOEligibility: 'N',
		MinQuantity:    5,
		ExtBlock:       ExtBlock{Extensions: ext},
	}
	wire := mustFrame(t, PacketSequencedData, enter)

	d, err := NewDecoder(WithDirection(DirInbound))
	if err != nil {
		t.Fatalf("NewDecoder: %v", err)
	}
	events := feedAll(t, d, wire)
	if len(events) != 1 || events[0].Kind != KindMessage {
		t.Fatalf("want single message event, got %+v", events)
	}
	got, ok := events[0].Message.(*EnterOrder)
	if !ok {
		t.Fatalf("want *EnterOrder, got %T", events[0].Message)
	}
	if got.UserRefNum != 42 || got.Quantity != 1000 || got.Price != 1234567 ||
		got.Side != byte(SideBuy) || got.MinQuantity != 5 || got.TimeInForce != '0' {
		t.Fatalf("fixed fields mismatch: %+v", got)
	}
	if v, ok := got.GetExtension(TagFirm); !ok || string(v) != "ACME" {
		t.Fatalf("extension Firm mismatch: %v %v", v, ok)
	}

	rewire, err := MarshalMessage(PacketSequencedData, got)
	if err != nil {
		t.Fatalf("re-marshal: %v", err)
	}
	if !bytes.Equal(wire, rewire) {
		t.Fatalf("round trip not byte-identical\nwant %x\n got %x", wire, rewire)
	}
}

func TestAllMessageRoundTrip(t *testing.T) {
	cases := []struct {
		name string
		dir  Direction
		msg  Message
	}{
		{"enter", DirInbound, &EnterOrder{UserRefNum: 1, Side: 'B', Quantity: 7, Price: 9, MinQuantity: 2}},
		{"replace", DirInbound, &ReplaceOrder{ExistingUserRefNum: 1, ReplacementUserRefNum: 2, Quantity: 8, Price: 3, MinQuantity: 1}},
		{"cancel", DirInbound, &CancelOrder{UserRefNum: 1, Quantity: 0}},
		{"modify", DirInbound, &ModifyOrder{UserRefNum: 1, Side: 'T', Quantity: 4}},
		{"system", DirOutbound, &SystemEvent{Timestamp: 123, EventCode: 'S'}},
		{"accepted", DirOutbound, &OrderAccepted{Timestamp: 1, UserRefNum: 2, Side: 'B', Quantity: 3, Price: 4, OrderRefNum: 99}},
		{"replaced", DirOutbound, &OrderReplaced{Timestamp: 1, UserRefNum: 2, Quantity: 3, Price: 4, OrderRefNum: 100}},
		{"executed", DirOutbound, &OrderExecuted{Timestamp: 5, UserRefNum: 2, Quantity: 30, Price: 40, LiquidityFlag: 'A', MatchNumber: 77}},
		{"broken", DirOutbound, &BrokenTrade{Timestamp: 5, MatchNumber: 77, Reason: 'C'}},
		{"canceled", DirOutbound, &OrderCanceled{Timestamp: 5, UserRefNum: 2, Quantity: 0, CancelCode: 'U'}},
		{"rejected", DirOutbound, &OrderRejected{Timestamp: 5, UserRefNum: 2, RejectReason: 'T'}},
		{"modified", DirOutbound, &OrderModified{Timestamp: 5, UserRefNum: 2, Side: 'S', Quantity: 6}},
		{"priority", DirOutbound, &OrderPriorityUpdate{Timestamp: 5, UserRefNum: 2, Price: 4, Display: 'Y', OrderRefNum: 88}},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			wire, err := MarshalMessage(PacketSequencedData, tc.msg)
			if err != nil {
				t.Fatalf("marshal: %v", err)
			}
			d, _ := NewDecoder(WithDirection(tc.dir))
			events := feedAll(t, d, wire)
			if len(events) != 1 || events[0].Kind != KindMessage {
				t.Fatalf("want message, got %+v", events)
			}
			rewire, err := MarshalMessage(PacketSequencedData, events[0].Message)
			if err != nil {
				t.Fatalf("remarshal: %v", err)
			}
			if !bytes.Equal(wire, rewire) {
				t.Fatalf("%s not byte-identical\nwant %x\n got %x", tc.name, wire, rewire)
			}
		})
	}
}

func TestAppendageEdgeCases(t *testing.T) {
	// cancelPayload 返回撤单报单的 OUCH 载荷（含 2 字节零附录长度字段）。
	cancelPayload := func() []byte {
		b, _ := MarshalPayload(&CancelOrder{UserRefNum: 1, Quantity: 0})
		return b
	}
	frameOf := func(payload []byte) []byte {
		b, err := MarshalFrame(PacketSequencedData, payload)
		if err != nil {
			t.Fatalf("frame: %v", err)
		}
		return b
	}

	t.Run("truncated element", func(t *testing.T) {
		payload := cancelPayload()
		putU16(payload[len(payload)-2:], 3) // 声明 3 字节附录却不提供
		wire := frameOf(payload)
		d, _ := NewDecoder(WithDirection(DirInbound))
		events := feedAll(t, d, wire)
		if !rejectIs(events, ErrAppendageLengthMismatch) {
			t.Fatalf("want length mismatch, got %+v", events)
		}
	})

	t.Run("element length overshoots", func(t *testing.T) {
		payload := cancelPayload()
		elems := []byte{5, TagFirm, 'A'} // 元素自声明总长 5，实际仅 3 字节
		putU16(payload[len(payload)-2:], uint16(len(elems)))
		payload = append(payload, elems...)
		wire := frameOf(payload)
		d, _ := NewDecoder(WithDirection(DirInbound))
		events := feedAll(t, d, wire)
		if !rejectIs(events, ErrAppendageTruncated) {
			t.Fatalf("want truncated, got %+v", events)
		}
	})

	t.Run("duplicate tag", func(t *testing.T) {
		elems := []byte{
			2, TagFirm, 'A',
			2, TagFirm, 'B',
		}
		payload := cancelPayload()
		putU16(payload[len(payload)-2:], uint16(len(elems)))
		payload = append(payload, elems...)
		wire := frameOf(payload)
		d, _ := NewDecoder(WithDirection(DirInbound))
		events := feedAll(t, d, wire)
		if !rejectIs(events, ErrDuplicateTag) {
			t.Fatalf("want duplicate tag, got %+v", events)
		}
	})

	t.Run("zero tag rejected", func(t *testing.T) {
		elems := []byte{2, 0, 'A'}
		payload := cancelPayload()
		putU16(payload[len(payload)-2:], uint16(len(elems)))
		payload = append(payload, elems...)
		wire := frameOf(payload)
		d, _ := NewDecoder(WithDirection(DirInbound))
		if !rejectIs(feedAll(t, d, wire), ErrAppendageOverflow) {
			t.Fatalf("want overflow for zero tag")
		}
	})

	t.Run("element length zero overflow", func(t *testing.T) {
		elems := []byte{0}
		payload := cancelPayload()
		putU16(payload[len(payload)-2:], uint16(len(elems)))
		payload = append(payload, elems...)
		wire := frameOf(payload)
		d, _ := NewDecoder(WithDirection(DirInbound))
		if !rejectIs(feedAll(t, d, wire), ErrAppendageOverflow) {
			t.Fatalf("want overflow for zero length element")
		}
	})
}

func rejectIs(events []Event, target error) bool {
	for _, e := range events {
		if e.Kind == KindReject && errors.Is(e.Reject.Err, target) {
			return true
		}
	}
	return false
}
