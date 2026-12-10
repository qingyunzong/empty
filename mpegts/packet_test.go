package mpegts

import (
	"bytes"
	"errors"
	"testing"
)

func TestDecodeHeaderAndRoundTrip(t *testing.T) {
	payload := testPayload(PacketSize-headerSize, 0x11)
	raw := buildTestPacket(t, PID(0x1fff), 0x0f, AdaptationPayloadOnly, nil, payload)
	raw[1] |= 0xe0

	packet, err := DecodePacket(raw)
	if err != nil {
		t.Fatalf("DecodePacket returned error: %v", err)
	}
	if !packet.TEI || !packet.PayloadUnitStart || !packet.TransportPriority {
		t.Fatalf("header flags not decoded: TEI=%v PUSI=%v priority=%v",
			packet.TEI, packet.PayloadUnitStart, packet.TransportPriority)
	}
	if packet.PID != 0x1fff || packet.ContinuityCounter != 0x0f {
		t.Fatalf("PID/CC = %#x/%d", packet.PID, packet.ContinuityCounter)
	}
	if packet.ScramblingControl != ScramblingUnscrambled ||
		packet.AdaptationControl != AdaptationPayloadOnly {
		t.Fatalf("control fields = scrambling %d adaptation %d",
			packet.ScramblingControl, packet.AdaptationControl)
	}
	if !bytes.Equal(packet.Payload, payload) {
		t.Fatal("payload does not match input")
	}

	encoded, err := packet.EncodeArray()
	if err != nil {
		t.Fatalf("EncodeArray returned error: %v", err)
	}
	if !bytes.Equal(encoded[:], raw) {
		t.Fatalf("round-trip bytes differ\nwant: %x\ngot:  %x", raw[:32], encoded[:32])
	}
	marshaled, err := packet.MarshalBinary()
	if err != nil || !bytes.Equal(marshaled, raw) {
		t.Fatalf("MarshalBinary round trip failed: err=%v equal=%v", err, bytes.Equal(marshaled, raw))
	}
}

func TestDecodePCRAdaptationOnlyRoundTrip(t *testing.T) {
	pcr := PCR{Base: 0x123456789, Extension: 0x1ff, Reserved: 0x3f}
	content := []byte{0x10}
	content = pcr.appendTo(content)
	content = padStuffing(content, maxAdaptationLength)
	raw := buildTestPacket(t, PID(0x0000), 0x00, AdaptationFieldOnly, content, nil)

	packet, err := DecodePacket(raw)
	if err != nil {
		t.Fatalf("DecodePacket returned error: %v", err)
	}
	if packet.Adaptation == nil || packet.Adaptation.PCR == nil {
		t.Fatal("PCR adaptation field was not decoded")
	}
	got := packet.Adaptation.PCR
	if got.Base != pcr.Base || got.Extension != pcr.Extension || got.Reserved != pcr.Reserved {
		t.Fatalf("PCR mismatch: got %+v want %+v", got, pcr)
	}
	if got.ClockTicks() != pcr.Base*300+uint64(pcr.Extension) {
		t.Fatalf("PCR clock ticks = %d", got.ClockTicks())
	}
	if len(packet.Adaptation.Stuffing) != maxAdaptationLength-7 {
		t.Fatalf("stuffing length = %d", len(packet.Adaptation.Stuffing))
	}
	encoded, err := packet.EncodeArray()
	if err != nil {
		t.Fatalf("EncodeArray returned error: %v", err)
	}
	if !bytes.Equal(encoded[:], raw) {
		t.Fatalf("PCR round-trip bytes differ")
	}
}

func TestDecodeAdaptationFlagsPrivateAndExtensionRoundTrip(t *testing.T) {
	pcr := PCR{Base: 42, Extension: 7, Reserved: 0x3f}
	extension := &AdaptationExtension{
		Flags:         0xff,
		LTW:           &LTWOffset{OffsetFlag: true, Offset: 0x1234},
		PiecewiseRate: ptrUint32(0x1aaaaa),
		SeamlessSplice: &SeamlessSplice{
			SpliceType: 0x9,
			DTSNextAU:  0x123456789,
			MarkerBits: true,
		},
	}
	extensionContent, err := extension.marshal()
	if err != nil {
		t.Fatalf("marshal extension: %v", err)
	}
	privateData := []byte{0xaa, 0xbb, 0xcc}
	content := []byte{0xf3}
	content = pcr.appendTo(content)
	content = append(content, byte(len(privateData)))
	content = append(content, privateData...)
	content = append(content, byte(len(extensionContent)))
	content = append(content, extensionContent...)
	content = append(content, 0xff, 0xff, 0xff, 0xff)

	payload := testPayload(PacketSize-5-len(content), 0x77)
	raw := buildTestPacket(t, PID(0x0100), 0x05, AdaptationFieldAndPayload, content, payload)

	packet, err := DecodePacket(raw)
	if err != nil {
		t.Fatalf("DecodePacket returned error: %v", err)
	}
	af := packet.Adaptation
	if !af.DiscontinuityIndicator || !af.RandomAccessIndicator || !af.ElementaryStreamPriority {
		t.Fatal("adaptation indicators not decoded")
	}
	if af.PCR == nil || af.PCR.Base != 42 || af.PCR.Extension != 7 {
		t.Fatalf("PCR not decoded: %+v", af.PCR)
	}
	if !af.HasPrivateData || !bytes.Equal(af.PrivateData, privateData) {
		t.Fatalf("private data = %#v, present=%v", af.PrivateData, af.HasPrivateData)
	}
	if af.Extension == nil || af.Extension.LTW == nil || af.Extension.PiecewiseRate == nil ||
		af.Extension.SeamlessSplice == nil {
		t.Fatalf("extension fields not decoded: %+v", af.Extension)
	}
	if af.Extension.LTW.Offset != 0x1234 || !af.Extension.LTW.OffsetFlag {
		t.Fatalf("LTW mismatch: %+v", af.Extension.LTW)
	}
	if *af.Extension.PiecewiseRate != 0x1aaaaa {
		t.Fatalf("piecewise rate = %#x", *af.Extension.PiecewiseRate)
	}
	seamless := af.Extension.SeamlessSplice
	if seamless.SpliceType != 0x9 || seamless.DTSNextAU != 0x123456789 || !seamless.MarkerBits {
		t.Fatalf("seamless splice mismatch: %+v", seamless)
	}
	if len(af.Stuffing) != 4 {
		t.Fatalf("stuffing = %d bytes", len(af.Stuffing))
	}
	if !bytes.Equal(packet.Payload, payload) {
		t.Fatal("payload mismatch")
	}
	encoded, err := packet.EncodeArray()
	if err != nil {
		t.Fatalf("EncodeArray: %v", err)
	}
	if !bytes.Equal(encoded[:], raw) {
		t.Fatalf("complex adaptation round trip differs\nwant %x\ngot  %x", raw, encoded[:])
	}
}

func TestDecodeZeroLengthAdaptation(t *testing.T) {
	payload := testPayload(183, 0x01)
	raw := buildTestPacket(t, PID(0x0000), 0x01, AdaptationFieldAndPayload, []byte{}, payload)
	packet, err := DecodePacket(raw)
	if err != nil {
		t.Fatalf("zero-length adaptation rejected: %v", err)
	}
	if packet.Adaptation == nil || packet.Adaptation.Length != 0 || len(packet.Payload) != 183 {
		t.Fatalf("unexpected zero adaptation decode: %+v payload=%d", packet.Adaptation, len(packet.Payload))
	}
	encoded, err := packet.EncodeArray()
	if err != nil || !bytes.Equal(encoded[:], raw) {
		t.Fatalf("zero adaptation round trip failed: err=%v equal=%v", err, bytes.Equal(encoded[:], raw))
	}
}

func TestDecodeMalformedPacketsRejected(t *testing.T) {
	validPayload := testPayload(PacketSize-headerSize, 0x01)
	valid := buildTestPacket(t, PID(0x0100), 0x01, AdaptationPayloadOnly, nil, validPayload)

	adaptContent := []byte{0x10, 0x11, 0x22}
	adaptOverrun := buildTestPacket(t, PID(0x0100), 0x02, AdaptationFieldAndPayload,
		adaptContent, testPayload(PacketSize-5-len(adaptContent), 0x02))
	adaptOverrun[4] = 2

	illegalStuffing := buildTestPacket(t, PID(0x0100), 0x03, AdaptationFieldAndPayload,
		[]byte{0x00, 0x00}, testPayload(PacketSize-7, 0x03))

	extensionOverrunContent := []byte{0x01, 0x05, 0x00}
	extensionOverrun := buildTestPacket(t, PID(0x0100), 0x04, AdaptationFieldAndPayload,
		extensionOverrunContent, testPayload(PacketSize-5-len(extensionOverrunContent), 0x04))

	adaptOnlyShort := make([]byte, PacketSize)
	adaptOnlyShort[0] = SyncByte
	adaptOnlyShort[3] = byte(AdaptationFieldOnly) << 4
	adaptOnlyShort[4] = 10

	adaptPayloadTooLong := make([]byte, PacketSize)
	adaptPayloadTooLong[0] = SyncByte
	adaptPayloadTooLong[3] = byte(AdaptationFieldAndPayload) << 4
	adaptPayloadTooLong[4] = 183

	tests := []struct {
		name   string
		packet []byte
		want   error
	}{
		{"bad sync", mutateCopy(valid, func(b []byte) { b[0] = 0x00 }), ErrSync},
		{"reserved adaptation control", mutateCopy(valid, func(b []byte) { b[3] &= 0x0f }), ErrReservedAdaptationControl},
		{"adaptation length overflow", mutateCopy(valid, func(b []byte) {
			b[3] = byte(AdaptationFieldAndPayload)<<4 | 1
			b[4] = 184
		}), ErrAdaptationLength},
		{"adaptation-only too short", adaptOnlyShort, ErrAdaptationLength},
		{"adaptation plus payload length 183", adaptPayloadTooLong, ErrAdaptationLength},
		{"illegal stuffing", illegalStuffing, ErrIllegalStuffing},
		{"PCR overrun", adaptOverrun, ErrAdaptationBounds},
		{"extension overrun", extensionOverrun, ErrAdaptationExtension},
		{"truncated 187", make([]byte, 187), ErrTruncated},
		{"empty", nil, ErrTruncated},
		{"too long", make([]byte, 189), ErrPacketLength},
	}

	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			packet, err := DecodePacket(tt.packet)
			if packet != nil {
				t.Fatalf("expected nil packet, got %+v", packet)
			}
			if err == nil {
				t.Fatal("expected rejection, got nil")
			}
			if !errors.Is(err, tt.want) {
				t.Fatalf("error = %v, want errors.Is %v", err, tt.want)
			}
			var rejection *Rejection
			if !errors.As(err, &rejection) {
				t.Fatalf("error %T is not *Rejection", err)
			}
		})
	}
}

func TestDecodeRandomBytesNeverPanics(t *testing.T) {
	rng := newDeterministicRNG(98765)
	for i := 0; i < 5000; i++ {
		length := rng.Intn(260)
		data := make([]byte, length)
		_, _ = rng.Read(data)
		_, _ = DecodePacket(data)
		if length == PacketSize {
			_, _ = ParseBytes(data)
			parser := NewParser()
			_ = parser.Feed(data)
			_ = parser.Flush()
		}
	}
}

func mutateCopy(input []byte, mutate func([]byte)) []byte {
	output := append([]byte(nil), input...)
	mutate(output)
	return output
}

func TestEncoderStreamingRoundTrip(t *testing.T) {
	payload := testPayload(PacketSize-headerSize, 0x09)
	raw := buildTestPacket(t, PID(0x0100), 0x02, AdaptationPayloadOnly, nil, payload)
	packet, err := DecodePacket(raw)
	if err != nil {
		t.Fatalf("DecodePacket: %v", err)
	}

	var buffer bytes.Buffer
	encoder := NewEncoder(&buffer)
	if err := encoder.WritePacket(packet); err != nil {
		t.Fatalf("WritePacket: %v", err)
	}
	if !bytes.Equal(buffer.Bytes(), raw) {
		t.Fatal("streaming encoder output does not match original packet")
	}
}
