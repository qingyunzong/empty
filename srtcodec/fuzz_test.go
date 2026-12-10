package srtcodec

import (
	"encoding/binary"
	"testing"
)

// TestFuzzNoPanic feeds pseudo-random byte strings through both the packet
// and stream parsers. No input may ever panic, regardless of layout.
func TestFuzzNoPanic(t *testing.T) {
	rng := newLcg(0x5eed)
	for iter := 0; iter < 4000; iter++ {
		n := rng.Intn(140)
		buf := make([]byte, n)
		for i := range buf {
			buf[i] = byte(rng.Intn(256))
		}
		func() {
			defer func() {
				if r := recover(); r != nil {
					t.Fatalf("packet parser panicked on %x: %v", buf, r)
				}
			}()
			_, _ = ParsePacket(buf)
		}()

		// Same bytes as a framed stream with a plausible length prefix.
		stream := make([]byte, LengthFieldSize+n)
		binary.BigEndian.PutUint32(stream, uint32(n))
		copy(stream[LengthFieldSize:], buf)
		safeDrain(t, stream)
	}
}

func safeDrain(t *testing.T, stream []byte) {
	t.Helper()
	defer func() {
		if r := recover(); r != nil {
			t.Fatalf("stream parser panicked on %x: %v", stream, r)
		}
	}()
	dec, err := Feed(stream, WithMaxBuffer(512))
	if err != nil {
		t.Fatal(err)
	}
	for {
		_, err := dec.Next()
		if err != nil {
			return
		}
	}
}

func TestNAKHighBitBoundary(t *testing.T) {
	// A single loss at 0x7FFFFFFF is legal; a range ending at 0x80000000
	// cannot be encoded because the high bit is the range marker.
	p := &Packet{
		Type: PacketNAK,
		NAK:  []NAKRange{{First: 0x7FFFFFFF, Last: 0x7FFFFFFF}},
	}
	raw, err := Encode(p)
	if err != nil {
		t.Fatal(err)
	}
	got, err := ParsePacket(raw)
	if err != nil {
		t.Fatal(err)
	}
	if len(got.NAK) != 1 || got.NAK[0].First != 0x7FFFFFFF {
		t.Fatalf("bad NAK decode: %+v", got.NAK)
	}

	bad := &Packet{Type: PacketNAK, NAK: []NAKRange{{First: 0x7FFFFFFE, Last: 0x80000000}}}
	if _, err := Encode(bad); err == nil {
		t.Fatal("expected error for range crossing the marker bit")
	}
}

// lcg is a tiny deterministic generator so the fuzz test needs no global
// rand source and stays race-free.
type lcg struct{ state uint64 }

func newLcg(seed uint64) *lcg { return &lcg{state: seed} }

func (l *lcg) Intn(n int) int {
	l.state = l.state*6364136223846793005 + 1442695040888963407
	return int((l.state >> 33) % uint64(n))
}
