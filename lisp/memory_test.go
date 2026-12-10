package lisp

import (
	"testing"
)

func TestDefaultMemoryCeiling(t *testing.T) {
	d := NewDecoder(nil)
	if d.cfg.MaxFrameBytes != DefaultMaxFrameBytes {
		t.Fatalf("default ceiling = %d, want %d", d.cfg.MaxFrameBytes, DefaultMaxFrameBytes)
	}
	if DefaultMaxFrameBytes > 4<<20 {
		t.Fatal("default ceiling must not exceed 4 MiB")
	}

	// Feed a frame whose record count claims far more structure than the
	// budget can hold; buffering must stop at the ceiling.
	header := []byte{uint8(TypeMapReply) << 4, 0, 0, 255, 0, 0, 0, 0, 0, 0, 0, 0}
	if _, err := d.Write(header); err != nil {
		t.Fatal(err)
	}
	chunk := make([]byte, 4096)
	var wrote int
	for {
		n, err := d.Write(chunk)
		if err != nil {
			fe := err.(*FrameError)
			if fe.Kind != KindMemoryLimit {
				t.Fatalf("want KindMemoryLimit, got %v", err)
			}
			break
		}
		wrote += n
		if wrote > DefaultMaxFrameBytes {
			t.Fatal("decoder buffered beyond the 4 MiB ceiling")
		}
	}
	if d.Buffered() > DefaultMaxFrameBytes {
		t.Fatalf("held %d bytes, ceiling is %d", d.Buffered(), DefaultMaxFrameBytes)
	}

	// A decoder stays dead after a fatal error.
	if _, err := d.Write(chunk[:1]); err == nil {
		t.Fatal("write after fatal error unexpectedly succeeded")
	}
}

func TestCustomSmallCeiling(t *testing.T) {
	const ceiling = 32
	d := NewDecoder(&Config{MaxFrameBytes: ceiling})
	wire, _ := Marshal(sampleReply())
	if len(wire) <= ceiling {
		t.Fatalf("test fixture too small: %d", len(wire))
	}
	_, err := d.Write(wire)
	if err == nil || err.(*FrameError).Kind != KindMemoryLimit {
		t.Fatalf("want KindMemoryLimit, got %v", err)
	}
}

func TestBufferReuseAfterReset(t *testing.T) {
	d := NewDecoder(nil)
	wire, _ := Marshal(sampleReply())
	for cycle := 0; cycle < 5; cycle++ {
		d.Reset()
		if _, err := d.Write(wire); err != nil {
			t.Fatal(err)
		}
		m, err := d.Next()
		if err != nil || m == nil {
			t.Fatalf("cycle %d: %v", cycle, err)
		}
	}
	if d.Buffered() != 0 {
		t.Fatalf("buffer not drained: %d", d.Buffered())
	}
}
