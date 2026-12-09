package llmnr

import (
	"errors"
	"testing"
)

func TestFramerReassembly(t *testing.T) {
	frame := validQuery()
	prefixed := appendBeUint16(nil, uint16(len(frame)))
	prefixed = append(prefixed, frame...)

	framer := NewFramer()

	// Feed one byte at a time to simulate adversarial fragmentation.
	for _, octet := range prefixed {
		framer.Feed([]byte{octet})
		got, err := framer.Next()
		if err != nil {
			if !errors.Is(err, ErrIncompleteFrame) {
				t.Fatalf("unexpected framer err: %v", err)
			}
			continue
		}
		if !equalBytes(got, frame) {
			t.Fatal("reassembled frame mismatch")
		}
	}
	if framer.Buffered() != 0 {
		t.Fatalf("leftover buffered bytes: %d", framer.Buffered())
	}
}

func TestFramerMultipleAndLimits(t *testing.T) {
	frame := validResponse()
	stream := appendBeUint16(nil, uint16(len(frame)))
	stream = append(stream, frame...)
	stream = append(stream, stream...)

	framer := NewFramer()
	framer.Feed(stream)

	for i := 0; i < 2; i++ {
		got, err := framer.Next()
		if err != nil {
			t.Fatalf("frame %d: %v", i, err)
		}
		if !equalBytes(got, frame) {
			t.Fatalf("frame %d mismatch", i)
		}
	}
	if _, err := framer.Next(); !errors.Is(err, ErrIncompleteFrame) {
		t.Fatalf("empty stream: got %v", err)
	}

	small := NewFramerWithMax(8)
	small.Feed(stream)
	if _, err := small.Next(); !errors.Is(err, ErrFrameTooLarge) {
		t.Fatalf("limit: got %v", err)
	}

	empty := NewFramer()
	empty.Feed([]byte{0, 0, 0})
	if _, err := empty.Next(); !errors.Is(err, ErrEmptyTCPFrame) {
		t.Fatalf("empty frame: got %v", err)
	}
	if empty.Buffered() != 1 {
		t.Fatalf("empty frame not skipped, buffered=%d", empty.Buffered())
	}
}

func equalBytes(a, b []byte) bool {
	if len(a) != len(b) {
		return false
	}
	for i := range a {
		if a[i] != b[i] {
			return false
		}
	}
	return true
}
