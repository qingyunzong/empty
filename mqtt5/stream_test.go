package mqtt5

import (
	"bytes"
	"reflect"
	"testing"
)

// TestArbitrarySplits feeds each encoded packet one byte at a time (and
// then at every possible split width) and asserts the streamed result
// matches the one-shot Decode result exactly.
func TestArbitrarySplits(t *testing.T) {
	for _, p := range samplePackets() {
		wire, err := p.Encode(nil)
		if err != nil {
			t.Fatal(err)
		}
		want, n, err := Decode(wire)
		if err != nil {
			t.Fatal(err)
		}
		if n != len(wire) {
			t.Fatalf("frame length mismatch for %s", p.Header.Type)
		}

		for step := 1; step <= len(wire)+1; step++ {
			dec := NewStreamDecoder()
			var got *Packet
			for off := 0; off < len(wire); off += step {
				end := off + step
				if end > len(wire) {
					end = len(wire)
				}
				if err := dec.Feed(wire[off:end]); err != nil {
					t.Fatalf("%s step=%d feed: %v", p.Header.Type, step, err)
				}
				g, gerr := dec.Next()
				if off+step < len(wire) {
					if gerr == nil {
						t.Fatalf("%s step=%d: premature packet at offset %d", p.Header.Type, step, off)
					}
					if ErrorCode(gerr) != CodeTruncated {
						t.Fatalf("%s step=%d: unexpected error %v", p.Header.Type, step, gerr)
					}
					continue
				}
				if gerr != nil {
					t.Fatalf("%s step=%d final: %v", p.Header.Type, step, gerr)
				}
				got = g
			}
			if !reflect.DeepEqual(got, want) {
				t.Fatalf("%s step=%d stream/oneshot mismatch\nwant %#v\ngot  %#v", p.Header.Type, step, want, got)
			}
			if dec.Buffered() != 0 {
				t.Fatalf("%s step=%d leftover %d bytes", p.Header.Type, step, dec.Buffered())
			}
		}
	}
}

// TestStreamMultiPacketsSplits concatenates several packets and splits the
// whole stream at every boundary, checking packet-by-packet equivalence.
func TestStreamMultiPacketsSplits(t *testing.T) {
	var stream []byte
	var wants []*Packet
	for _, p := range samplePackets() {
		w, err := p.Encode(nil)
		if err != nil {
			t.Fatal(err)
		}
		stream = append(stream, w...)
		decoded, _, err := Decode(w)
		if err != nil {
			t.Fatal(err)
		}
		wants = append(wants, decoded)
	}

	for step := 1; step <= 7; step++ {
		dec := NewStreamDecoder()
		var gots []*Packet
		for off := 0; off < len(stream); off += step {
			end := off + step
			if end > len(stream) {
				end = len(stream)
			}
			if err := dec.Feed(stream[off:end]); err != nil {
				t.Fatalf("step=%d feed: %v", step, err)
			}
			for {
				p, err := dec.Next()
				if err != nil {
					if ErrorCode(err) != CodeTruncated {
						t.Fatalf("step=%d: %v", step, err)
					}
					break
				}
				gots = append(gots, p)
			}
		}
		if len(gots) != len(wants) {
			t.Fatalf("step=%d got %d packets, want %d", step, len(gots), len(wants))
		}
		for i := range wants {
			if !reflect.DeepEqual(gots[i], wants[i]) {
				t.Fatalf("step=%d packet %d mismatch", step, i)
			}
		}
	}
}

func TestPacketReader(t *testing.T) {
	var stream []byte
	for _, p := range samplePackets() {
		w, err := p.Encode(nil)
		if err != nil {
			t.Fatal(err)
		}
		stream = append(stream, w...)
	}
	pr := NewPacketReader(bytes.NewReader(stream))
	for i, want := range samplePackets() {
		got, err := pr.ReadPacket()
		if err != nil {
			t.Fatalf("read %d: %v", i, err)
		}
		if got.Header.Type != want.Header.Type {
			t.Fatalf("packet %d: got %s want %s", i, got.Header.Type, want.Header.Type)
		}
	}
}
