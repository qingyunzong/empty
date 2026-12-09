package trackscan

import "testing"

func TestGuardFitsAndSlice(t *testing.T) {
	g := NewGuard(7, 10)
	buf := make([]byte, 10)
	for i := range buf {
		buf[i] = byte(i + 1)
	}
	cases := []struct {
		off, n int
		ok     bool
	}{
		{0, 10, true},
		{0, 11, false},
		{9, 1, true},
		{9, 2, false},
		{-1, 1, false},
		{5, -1, false},
		{1 << 62, 1 << 62, false}, // overflow guard
	}
	for _, c := range cases {
		if got := g.Fits(c.off, c.n); got != c.ok {
			t.Fatalf("Fits(%d,%d)=%v want %v", c.off, c.n, got, c.ok)
		}
	}
	out, ok := g.Slice(buf, 2, 3)
	if !ok || len(out) != 3 || out[0] != 3 {
		t.Fatalf("Slice returned %v ok=%v", out, ok)
	}
	if _, ok := g.Slice(buf, 8, 4); ok {
		t.Fatal("Slice must reject region past physical end")
	}
	if g.Remaining(8) != 2 || g.Remaining(10) != 0 {
		t.Fatalf("Remaining arithmetic wrong: %d %d", g.Remaining(8), g.Remaining(10))
	}

	unbounded := NewGuard(0, 0)
	if !unbounded.Fits(0, 1<<30) || unbounded.Remaining(0) != -1 {
		t.Fatal("unbounded guard misbehaved")
	}
}

func TestGuardDecodeVLQ(t *testing.T) {
	g := NewGuard(0, 64)
	buf := []byte{0x00}
	if r := g.decodeVLQ(buf, 0, 0); !r.done || r.value != 0 || r.consumed != 1 || r.viol != nil {
		t.Fatalf("single byte VLQ wrong: %+v", r)
	}

	// 0x81 0x80 0x80 0x00 = 2097152, a legal four-byte encoding.
	buf = []byte{0x81, 0x80, 0x80, 0x00}
	r := g.decodeVLQ(buf, 0, 0)
	if !r.done || r.value != 1<<21 || r.consumed != 4 || r.viol != nil {
		t.Fatalf("four-byte VLQ wrong: %+v", r)
	}

	// Fifth continuation byte must be flagged with precise offset details.
	buf = []byte{0x81, 0x80, 0x80, 0x80, 0x00}
	r = g.decodeVLQ(buf, 10, 0)
	if r.viol == nil || r.viol.Code != CodeVLQTooLong || r.viol.Offset != 14 {
		t.Fatalf("expected VLQ over-length violation at offset 14, got %+v", r.viol)
	}

	// Truncated VLQ waits for more bytes instead of failing.
	buf = []byte{0x81, 0x80}
	if r = g.decodeVLQ(buf, 0, 0); r.done || r.viol != nil {
		t.Fatalf("partial VLQ must be incomplete, got %+v", r)
	}
}

func TestChannelDataLen(t *testing.T) {
	if channelDataLen(0x90) != 2 || channelDataLen(0xCE) != 1 || channelDataLen(0xF0) != -1 {
		t.Fatal("channel data length table wrong")
	}
}
