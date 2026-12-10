package natswire

import (
	"bytes"
	"errors"
	"testing"
)

func TestMalformedFrames(t *testing.T) {
	longLine := bytes.Repeat([]byte("A"), DefaultMaxControlLine+1)
	cases := []struct {
		name string
		wire []byte
		want error
	}{
		{"unknown verb", []byte("BOGUS x\r\n"), ErrUnknownOperation},
		{"verb prefix collision", []byte("PUBLIC a b 0\r\n"), ErrUnknownOperation},
		{"empty line", []byte("\r\n"), ErrMalformed},
		{"stray double space", []byte("PING \r\n"), ErrMalformed},
		{"connect not json", []byte("CONNECT not-json\r\n"), ErrInvalidJSON},
		{"connect missing arg", []byte("CONNECT\r\n"), ErrMalformed},
		{"info empty arg", []byte("INFO \r\n"), ErrMalformed},
		{"bad subject empty", []byte("PUB . b 0\r\n\r\n"), ErrBadSubject},
		{"bad subject trailing dot", []byte("PUB a. b 0\r\n\r\n"), ErrBadSubject},
		{"pub wildcard star", []byte("PUB a.* b 0\r\n\r\n"), ErrWildcardNotAllowed},
		{"pub wildcard gt", []byte("PUB a.> b 0\r\n\r\n"), ErrWildcardNotAllowed},
		{"sub bad wildcard", []byte("SUB ab*c g s\r\n"), ErrBadSubject},
		{"sub gt not last", []byte("SUB a.>.b g s\r\n"), ErrBadSubject},
		{"sub missing token", []byte("SUB a g\r\n"), ErrMalformed},
		{"negative length", []byte("PUB a b -1\r\n"), ErrNegativeLength},
		{"hex length", []byte("PUB a b 0x9\r\n"), ErrBadLength},
		{"signed length", []byte("PUB a b +9\r\n"), ErrBadLength},
		{"hpub header over total", []byte("HPUB a b 10 4\r\n"), ErrHeaderExceedsTotal},
		{"unsub bad count", []byte("UNSUB sid x\r\n"), ErrBadLength},
		{"err unquoted", []byte("-ERR oops\r\n"), ErrMalformed},
		{"control line too long", append(append([]byte{}, longLine...), '\r', '\n'), ErrControlLineTooLong},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			dec := mustDecoder(t, DefaultConfig())
			var got *ProtocolError
			err := dec.Feed(tc.wire, func(*Message) {})
			if !asProtocolError(err, &got) {
				t.Fatalf("expected ProtocolError, got %v", err)
			}
			if !errors.Is(err, tc.want) {
				t.Fatalf("error mismatch: got %v, want wraps %v", err, tc.want)
			}
			if err2 := dec.Feed([]byte("PING\r\n"), func(*Message) {}); !errors.Is(err2, tc.want) {
				t.Fatalf("fatal error not sticky: %v", err2)
			}
			dec.Reset()
			if err := dec.Feed([]byte("PING\r\n"), func(m *Message) {
				if m.Op != OpPing {
					t.Fatalf("after reset got %s", m.Op)
				}
			}); err != nil {
				t.Fatalf("after reset: %v", err)
			}
		})
	}
}

func TestMissingCRLFRejections(t *testing.T) {
	t.Run("unterminated control line", func(t *testing.T) {
		dec := mustDecoder(t, Config{MaxControlLine: 8, MaxBuffer: 64, MaxPayload: 32})
		err := dec.Feed([]byte("PINGPING"), func(*Message) {})
		if !errors.Is(err, ErrControlLineTooLong) {
			t.Fatalf("got %v", err)
		}
	})

	t.Run("unterminated payload", func(t *testing.T) {
		dec := mustDecoder(t, DefaultConfig())
		err := dec.Feed([]byte("PUB a b 5\r\nhello\nX"), func(*Message) {})
		if !errors.Is(err, ErrMissingCRLF) {
			t.Fatalf("got %v", err)
		}
		var pe *ProtocolError
		asProtocolError(err, &pe)
		if pe.Offset != 0 {
			t.Fatalf("offset = %d, want 0", pe.Offset)
		}
	})

	t.Run("lone CR is not a terminator", func(t *testing.T) {
		dec := mustDecoder(t, DefaultConfig())
		called := false
		if err := dec.Feed([]byte("PING\r"), func(*Message) { called = true }); err != nil {
			t.Fatalf("partial feed: %v", err)
		}
		if called {
			t.Fatal("frame emitted before LF")
		}
		if err := dec.Feed([]byte("\n"), func(m *Message) {
			if m.Op != OpPing {
				t.Fatalf("got %s", m.Op)
			}
		}); err != nil {
			t.Fatalf("completing feed: %v", err)
		}
	})
}

func TestPayloadLimit(t *testing.T) {
	cfg := Config{MaxControlLine: 256, MaxBuffer: 1024, MaxPayload: 4}

	dec := mustDecoder(t, cfg)
	err := dec.Feed([]byte("PUB a b 5\r\n"), func(*Message) {})
	if !errors.Is(err, ErrPayloadTooLarge) {
		t.Fatalf("declaration: got %v", err)
	}

	wire := append([]byte("PUB a b 4\r\n"), []byte("abcd")...)
	wire = append(wire, '\r', '\n')
	dec = mustDecoder(t, cfg)
	msg := decodeWith(t, dec, wire)
	if string(msg.Data) != "abcd" {
		t.Fatalf("data = %q", msg.Data)
	}
}

func TestBufferLimit(t *testing.T) {
	cfg := Config{MaxControlLine: 32, MaxBuffer: 32, MaxPayload: 1024}
	dec := mustDecoder(t, cfg)

	// Declaration (24) passes, but the whole frame needs 24 payload bytes
	// plus its CRLF and cannot fit alongside the control line in 32 bytes.
	big := append([]byte("PUB a b 24\r\n"), bytes.Repeat([]byte("x"), 40)...)
	err := dec.Feed(big, func(*Message) {})
	if !errors.Is(err, ErrBufferLimit) {
		t.Fatalf("got %v", err)
	}
	if dec.Buffered() > cfg.MaxBuffer {
		t.Fatalf("buffered %d > %d", dec.Buffered(), cfg.MaxBuffer)
	}

	dec = mustDecoder(t, cfg)
	err = dec.Feed(bytes.Repeat([]byte("Z"), 32), func(*Message) {})
	if !errors.Is(err, ErrControlLineTooLong) {
		t.Fatalf("control line: got %v", err)
	}
}

func TestZeroLengthPayloadFrame(t *testing.T) {
	dec := mustDecoder(t, DefaultConfig())
	count := 0
	err := dec.Feed([]byte("PUB a b 0\r\n\r\nPUB a b 0\r\n\r\n"), func(m *Message) {
		if len(m.Data) != 0 || m.TotalLen != 0 {
			t.Fatalf("unexpected payload: %+v", m)
		}
		count++
	})
	if err != nil {
		t.Fatalf("feed: %v", err)
	}
	if count != 2 {
		t.Fatalf("count = %d, want 2", count)
	}
}

func TestRejectionOffsetStable(t *testing.T) {
	good := []byte("PING\r\nPONG\r\n")
	bad := []byte("PUB a b 1\r\nXX\r\n")
	stream := append(append([]byte{}, good...), bad...)

	results := feedEverySplit(stream, DefaultConfig())
	want := int64(len(good))
	for split, off := range results {
		if off != want {
			t.Fatalf("split %d: offset %d, want %d", split, off, want)
		}
	}
}

func feedEverySplit(stream []byte, cfg Config) map[int]int64 {
	results := make(map[int]int64)
	for split := 1; split <= len(stream); split++ {
		dec := newDecoder(cfg)
		var perr *ProtocolError
		emit := func(*Message) {}
		err := dec.Feed(stream[:split], emit)
		if err == nil {
			err = dec.Feed(stream[split:], emit)
		}
		if asProtocolError(err, &perr) {
			results[split] = perr.Offset
		}
	}
	return results
}
