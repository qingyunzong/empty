package mqtt5

import (
	"bytes"
	"reflect"
	"testing"
)

func TestRoundTripAllPackets(t *testing.T) {
	for _, original := range samplePackets() {
		wire, err := original.Encode(nil)
		if err != nil {
			t.Fatalf("encode %s: %v", original.Header.Type, err)
		}
		got, n, err := Decode(wire)
		if err != nil {
			t.Fatalf("decode %s: %v", original.Header.Type, err)
		}
		if n != len(wire) {
			t.Fatalf("%s consumed %d of %d bytes", original.Header.Type, n, len(wire))
		}
		if !reflect.DeepEqual(got, original) {
			t.Fatalf("%s round trip mismatch\nwant %#v\ngot  %#v", original.Header.Type, original, got)
		}
		wire2, err := got.Encode(nil)
		if err != nil {
			t.Fatalf("re-encode %s: %v", original.Header.Type, err)
		}
		if !bytes.Equal(wire, wire2) {
			t.Fatalf("%s re-encode mismatch\n% x\n% x", original.Header.Type, wire, wire2)
		}
	}
}

func TestDecodeMultiPacketBuffer(t *testing.T) {
	var stream []byte
	for _, p := range samplePackets() {
		w, err := p.Encode(nil)
		if err != nil {
			t.Fatal(err)
		}
		stream = append(stream, w...)
	}
	dec := NewStreamDecoder()
	if err := dec.Feed(stream); err != nil {
		t.Fatal(err)
	}
	for i, want := range samplePackets() {
		got, err := dec.Next()
		if err != nil {
			t.Fatalf("packet %d (%s): %v", i, want.Header.Type, err)
		}
		if got.Header.Type != want.Header.Type {
			t.Fatalf("packet %d type: got %s want %s", i, got.Header.Type, want.Header.Type)
		}
	}
	if dec.Buffered() != 0 {
		t.Fatalf("expected drained buffer, got %d bytes", dec.Buffered())
	}
	if _, err := dec.Next(); ErrorCode(err) != CodeTruncated {
		t.Fatalf("expected truncated on empty decoder, got %v", err)
	}
}
