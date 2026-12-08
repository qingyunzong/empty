package mcodec

import (
	"errors"
	"testing"
)

func TestEmptyFeedAndFinish(t *testing.T) {
	d := NewDecoder(Config{})
	if n, err := d.Feed(nil); n != 0 || err != nil {
		t.Fatalf("empty feed: n=%d err=%v", n, err)
	}
	if _, err := d.Next(); !errors.Is(err, ErrNeedMoreData) {
		t.Fatalf("got %v", err)
	}
	if err := d.Finish(); err != nil {
		t.Fatalf("empty stream finish: %v", err)
	}
}

func TestResetReuse(t *testing.T) {
	d := NewDecoder(Config{})
	_, _ = d.Feed([]byte("mg key q\r\n"))
	if _, err := d.Next(); err != nil {
		t.Fatal(err)
	}
	if d.Protocol() != ProtocolMeta {
		t.Fatal("protocol not detected")
	}
	d.Reset()
	if d.Protocol() != ProtocolUnknown || d.Buffered() != 0 {
		t.Fatal("reset did not clear state")
	}
	// Reuse as a binary connection.
	wire := buildBinaryFrame(t, 0x80, OpGet, 0, 0, 0, nil, []byte("k"), nil)
	_, _ = d.Feed(wire)
	f, err := d.Next()
	if err != nil || f.Protocol != ProtocolBinary {
		t.Fatalf("reuse: %v %+v", err, f)
	}
}

func TestOversizedFeedRejectedBeforeGrowth(t *testing.T) {
	d := NewDecoder(Config{MaxFrameSize: 64})
	big := make([]byte, 128)
	big[0] = 'm'
	if _, err := d.Feed(big); !errors.Is(err, ErrFrameTooLarge) {
		t.Fatalf("got %v", err)
	}
	if d.Buffered() != 0 {
		t.Fatalf("oversized feed retained bytes: %d", d.Buffered())
	}
}

func TestForcedProtocolRejectsMismatch(t *testing.T) {
	d := NewDecoder(Config{Protocol: ProtocolBinary})
	_, _ = d.Feed([]byte("mg key\r\n"))
	if _, err := d.Next(); !errors.Is(err, ErrBadMagic) {
		t.Fatalf("got %v", err)
	}

	d2 := NewDecoder(Config{Protocol: ProtocolMeta})
	_, _ = d2.Feed([]byte{0x80})
	if _, err := d2.Next(); !errors.Is(err, ErrIllegalByte) {
		t.Fatalf("got %v", err)
	}
}
