package framecodec

import (
	"bytes"
	"testing"
)

func FuzzDecodeFrameRelay(f *testing.F) {
	seed, err := EncodeFrameRelaySNAP(1, [3]byte{0x00, 0x80, 0xC2}, 1, []byte{1, 2, 3})
	if err != nil {
		f.Fatal(err)
	}
	f.Add(seed)
	f.Add([]byte{0x00, 0x00, 0x00, 0x00, 0x03})
	f.Add([]byte{0x01})

	f.Fuzz(func(t *testing.T, packet []byte) {
		if len(packet) > MaxPacketSize {
			return
		}
		frame, err := DecodeFrameRelay(packet)
		if err != nil {
			return
		}
		if frame.Address.Length < 2 || frame.Address.Length > 4 {
			t.Fatalf("address length=%d", frame.Address.Length)
		}
		if frame.HeaderLength > len(packet) {
			t.Fatalf("header=%d packet=%d", frame.HeaderLength, len(packet))
		}
		if len(frame.Payload) != len(packet)-frame.HeaderLength {
			t.Fatalf("payload=%d packet=%d header=%d", len(frame.Payload), len(packet), frame.HeaderLength)
		}
		if frame.Address.Bytes[frame.Address.Length-1]&0x01 == 0 {
			t.Fatalf("EA not set")
		}
	})
}

func FuzzDecodeAAL5(f *testing.F) {
	seed, err := EncodeAAL5(bytes.Repeat([]byte{0xA5}, 93))
	if err != nil {
		f.Fatal(err)
	}
	f.Add(seed)
	f.Add(make([]byte, 48))

	f.Fuzz(func(t *testing.T, packet []byte) {
		if len(packet) > MaxPacketSize {
			return
		}
		pdu, err := DecodeAAL5WithOptions(packet, AAL5Options{SkipCRC: true})
		if err != nil {
			return
		}
		if len(packet) == 0 || len(packet)%48 != 0 {
			t.Fatalf("aligned packet length=%d", len(packet))
		}
		if len(pdu.Payload)+len(pdu.Padding) != len(packet)-8 {
			t.Fatalf("payload=%d padding=%d packet=%d", len(pdu.Payload), len(pdu.Padding), len(packet))
		}
		if len(pdu.Padding) > 47 {
			t.Fatalf("padding=%d", len(pdu.Padding))
		}
	})
}
