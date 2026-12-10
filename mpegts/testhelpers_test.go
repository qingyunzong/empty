package mpegts

import (
	"bytes"
	"testing"
)

func testPayload(length int, seed byte) []byte {
	payload := make([]byte, length)
	for i := range payload {
		payload[i] = seed + byte(i*17+3)
	}
	payload[0] = 0x47
	if length > 100 {
		payload[100] = 0x47
	}
	return payload
}

func buildTestPacket(tb testing.TB, pid PID, cc byte, control AdaptationControl,
	adaptationContent []byte, payload []byte) []byte {
	tb.Helper()
	raw := make([]byte, PacketSize)
	raw[0] = SyncByte
	raw[1] = byte(pid>>8) & 0x1f
	raw[2] = byte(pid)
	raw[3] = byte(control)<<4 | (cc & 0x0f)

	switch control {
	case AdaptationPayloadOnly:
		if len(payload) != PacketSize-headerSize {
			tb.Fatalf("payload-only length = %d, want %d", len(payload), PacketSize-headerSize)
		}
		copy(raw[headerSize:], payload)
	case AdaptationFieldOnly:
		if len(adaptationContent) != maxAdaptationLength {
			tb.Fatalf("adaptation-only content length = %d, want %d",
				len(adaptationContent), maxAdaptationLength)
		}
		raw[4] = byte(len(adaptationContent))
		copy(raw[5:], adaptationContent)
	case AdaptationFieldAndPayload:
		if len(adaptationContent) > maxAdaptationLengthPayload {
			tb.Fatalf("adaptation content length = %d, want <= %d",
				len(adaptationContent), maxAdaptationLengthPayload)
		}
		raw[4] = byte(len(adaptationContent))
		copy(raw[5:], adaptationContent)
		payloadStart := headerSize + adaptationLengthSize + len(adaptationContent)
		if len(payload) != PacketSize-payloadStart {
			tb.Fatalf("adaptation+payload length = %d, want %d",
				len(payload), PacketSize-payloadStart)
		}
		copy(raw[payloadStart:], payload)
	default:
		tb.Fatalf("unsupported adaptation control %d", control)
	}
	return raw
}

func padStuffing(content []byte, length int) []byte {
	if len(content) > length {
		panic("content too long for stuffing")
	}
	out := append([]byte(nil), content...)
	return append(out, bytes.Repeat([]byte{0xff}, length-len(out))...)
}

func ptrUint32(value uint32) *uint32 { return &value }

func collectEventFingerprints(events []*Event) []eventFingerprint {
	fingerprints := make([]eventFingerprint, 0, len(events))
	for _, event := range events {
		fingerprint := eventFingerprint{
			Type:   event.Type,
			Offset: event.Offset,
		}
		if event.Packet != nil {
			fingerprint.Raw = event.Packet.Raw
			fingerprint.Continuity = append([]ContinuityEvent(nil), event.Packet.Continuity...)
		}
		if event.Rejection != nil {
			fingerprint.Reason = event.Rejection.Reason.Error()
			fingerprint.FieldOffset = event.Rejection.FieldOffset
		}
		fingerprints = append(fingerprints, fingerprint)
	}
	return fingerprints
}

type eventFingerprint struct {
	Type        EventType
	Offset      int64
	Reason      string
	FieldOffset int
	Raw         [PacketSize]byte
	Continuity  []ContinuityEvent
}
