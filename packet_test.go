package ospfv3

import (
	"bytes"
	"testing"
)

func TestPacketRoundTrip(t *testing.T) {
	for _, want := range allPacketFixtures(t) {
		raw := mustMarshalPacket(t, want)
		got, err := DecodePacket(raw)
		if err != nil {
			t.Fatalf("decode %s: %v", want.Header.Type, err)
		}
		raw2, err := got.Marshal()
		if err != nil {
			t.Fatalf("re-marshal %s: %v", want.Header.Type, err)
		}
		if !bytes.Equal(raw, raw2) {
			t.Fatalf("%s did not round-trip:\n got %x\nwant %x",
				want.Header.Type, raw2, raw)
		}
		if got.Header.PacketLength != uint16(len(raw)) {
			t.Fatalf("packet length = %d, want %d", got.Header.PacketLength, len(raw))
		}
		if err := ValidatePacket(raw); err != nil {
			t.Fatalf("ValidatePacket(%s): %v", want.Header.Type, err)
		}
	}
}

func TestPacketHeaderAliases(t *testing.T) {
	types := []PacketType{
		PacketHello,
		PacketDD,
		PacketLSR,
		PacketLSU,
		PacketLSAck,
	}
	for _, typ := range types {
		if !typ.valid() {
			t.Fatalf("packet type %d should be valid", typ)
		}
	}
}

func TestPacketBufferReuse(t *testing.T) {
	l := routerLSATest(t)
	dst := make([]byte, 4096)
	var packet Packet
	var decoded LSA

	raw := mustMarshalLSA(t, l)
	if err := decoded.UnmarshalBinary(raw); err != nil {
		t.Fatal(err)
	}
	again := append([]byte(nil), raw...)
	if err := decoded.UnmarshalBinary(again); err != nil {
		t.Fatal(err)
	}

	p := lsuPacketTest(t)
	braw := mustMarshalPacket(t, p)
	if err := packet.UnmarshalBinary(braw); err != nil {
		t.Fatal(err)
	}
	if err := packet.UnmarshalBinary(braw); err != nil {
		t.Fatal(err)
	}
	if _, err := packet.MarshalTo(dst); err != nil {
		t.Fatal(err)
	}
}

func TestDecoderEncoderReuse(t *testing.T) {
	dec := NewDecoder()
	enc := NewEncoder()
	for _, l := range allLSAFixtures(t) {
		raw := mustMarshalLSA(t, l)
		got, err := dec.LSA(raw)
		if err != nil {
			t.Fatal(err)
		}
		if got.Header.Type != l.Header.Type {
			t.Fatalf("decoder returned stale LSA: %v", got.Header.Type)
		}
		out, err := enc.LSA(got)
		if err != nil {
			t.Fatal(err)
		}
		if !bytes.Equal(out, raw) {
			t.Fatalf("encoder reuse changed %s", l.Header.Type)
		}
	}
	for _, p := range allPacketFixtures(t) {
		raw := mustMarshalPacket(t, p)
		got, err := dec.Packet(raw)
		if err != nil {
			t.Fatal(err)
		}
		if !got.Header.Type.valid() {
			t.Fatalf("decoder returned invalid packet type: %v", got.Header.Type)
		}
		out, err := enc.Packet(got)
		if err != nil {
			t.Fatal(err)
		}
		if !bytes.Equal(out, raw) {
			t.Fatalf("encoder reuse changed %s", p.Header.Type)
		}
	}
}
