package mbus

import (
	"bytes"
	"errors"
	"sync"
	"testing"
)

type event struct {
	isErr bool
	raw   []byte
	typ   FrameType
	err   error
}

type collector struct {
	mu     sync.Mutex
	events []event
}

func (c *collector) onFrame(f *Frame) {
	c.mu.Lock()
	c.events = append(c.events, event{
		raw: append([]byte(nil), f.Raw()...),
		typ: f.Type(),
	})
	c.mu.Unlock()
}

func (c *collector) onError(e *FrameError) {
	c.mu.Lock()
	c.events = append(c.events, event{isErr: true, err: e.Err})
	c.mu.Unlock()
}

func newCollectingDecoder(opts ...Option) (*Decoder, *collector) {
	c := &collector{}
	all := append([]Option{WithFrameHandler(c.onFrame), WithErrorHandler(c.onError)}, opts...)
	return NewDecoder(all...), c
}

func feedChunks(t *testing.T, data []byte, maxChunk int) []event {
	t.Helper()
	d, c := newCollectingDecoder(WithRecordParsing())
	for start := 0; start < len(data); {
		n := maxChunk
		if start+n > len(data) {
			n = len(data) - start
		}
		if _, err := d.Write(data[start : start+n]); err != nil {
			t.Fatalf("write: %v", err)
		}
		start += n
	}
	return c.events
}

func feedBytes(t *testing.T, data []byte) []event {
	t.Helper()
	d, c := newCollectingDecoder(WithRecordParsing())
	for _, b := range data {
		if err := d.WriteByte(b); err != nil {
			t.Fatalf("write byte: %v", err)
		}
	}
	return c.events
}

func sameEvents(a, b []event) bool {
	if len(a) != len(b) {
		return false
	}
	for i := range a {
		x, y := a[i], b[i]
		if x.isErr != y.isErr {
			return false
		}
		if x.isErr {
			if !errors.Is(x.err, y.err) {
				return false
			}
			continue
		}
		if x.typ != y.typ || !bytes.Equal(x.raw, y.raw) {
			return false
		}
	}
	return true
}

func repeat(b byte, n int) []byte {
	out := make([]byte, n)
	for i := range out {
		out[i] = b
	}
	return out
}

func TestDecodeControlShortLong(t *testing.T) {
	longPayload := []byte{0x53, 0x01, 0x74, 0x03, 0x00, 0x00}
	longFrame, err := MarshalFrame(FrameLong, longPayload)
	if err != nil {
		t.Fatalf("marshal long: %v", err)
	}
	shortFrame, err := MarshalFrame(FrameShort, []byte{0x5B, 0x7A})
	if err != nil {
		t.Fatalf("marshal short: %v", err)
	}

	stream := []byte{0x00, 0x11} // leading garbage
	stream = append(stream, CharSingle)
	stream = append(stream, shortFrame...)
	stream = append(stream, longFrame...)

	events := feedBytes(t, stream)
	if len(events) != 3 {
		t.Fatalf("want 3 frame events, got %d: %+v", len(events), events)
	}
	want := []FrameType{FrameControl, FrameShort, FrameLong}
	for i, ev := range events {
		if ev.isErr || ev.typ != want[i] {
			t.Fatalf("event %d = %+v, want %s", i, ev, want[i])
		}
	}
}

func TestLongFrameFieldsAndRoundTrip(t *testing.T) {
	payload := []byte{0x53, 0xFE, 0x04, 0x12, 0x34, 0x56, 0x78}
	raw, err := MarshalFrame(FrameLong, payload)
	if err != nil {
		t.Fatal(err)
	}
	if raw[0] != CharStartLong || raw[1] != byte(len(payload)) ||
		raw[2] != byte(len(payload)) || raw[3] != CharStartLong ||
		raw[len(raw)-1] != CharStop {
		t.Fatalf("long frame envelope wrong: % x", raw)
	}

	d := NewDecoder(WithFrameHandler(func(f *Frame) {
		if f.Type() != FrameLong || f.Length() != len(payload) {
			t.Fatalf("bad frame header: %+v", f)
		}
		if !bytes.Equal(f.Payload(), payload) || !bytes.Equal(f.Raw(), raw) {
			t.Fatalf("payload/raw mismatch")
		}
		if f.Control() != 0x53 || f.Address() != 0xFE {
			t.Fatalf("C/A fields wrong: %02X %02X", f.Control(), f.Address())
		}
		if !bytes.Equal(f.UserData(), payload[2:]) {
			t.Fatalf("user data mismatch")
		}
		clone := f.Clone()
		if !bytes.Equal(clone.Raw(), raw) || !bytes.Equal(clone.Payload(), payload) {
			t.Fatalf("clone mismatch")
		}
	}))
	if _, err := d.Write(raw); err != nil {
		t.Fatal(err)
	}
}

func TestStructuralViolations(t *testing.T) {
	good, _ := MarshalFrame(FrameLong, []byte{0x53, 0x01, 0x00})

	cases := []struct {
		name string
		mut  func([]byte)
		want error
	}{
		{"length mismatch", func(b []byte) { b[2] ^= 0x01 }, ErrLengthMismatch},
		{"reserved length", func(b []byte) { b[1], b[2] = 254, 254 }, ErrLengthRange},
		{"short length", func(b []byte) { b[1], b[2] = 2, 2 }, ErrLengthRange},
		{"missing second start", func(b []byte) { b[3] = 0x00 }, ErrSecondStart},
		{"bad checksum", func(b []byte) { b[len(b)-2] ^= 0xFF }, ErrChecksum},
		{"missing stop", func(b []byte) { b[len(b)-1] = 0x00 }, ErrStop},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			bad := append([]byte(nil), good...)
			tc.mut(bad)
			d, c := newCollectingDecoder()
			if _, err := d.Write(bad); err != nil {
				t.Fatal(err)
			}
			if len(c.events) == 0 || !c.events[0].isErr ||
				!errors.Is(c.events[0].err, tc.want) {
				t.Fatalf("want leading %v, got %+v", tc.want, c.events)
			}
		})
	}

	t.Run("short frame checksum", func(t *testing.T) {
		short, _ := MarshalFrame(FrameShort, []byte{0x5B, 0x7A})
		short[3] ^= 0x01
		events := feedBytes(t, short)
		if len(events) != 1 || !events[0].isErr ||
			!errors.Is(events[0].err, ErrChecksum) {
			t.Fatalf("want short checksum error, got %+v", events)
		}
	})
}

func TestResyncAfterCorruption(t *testing.T) {
	good, _ := MarshalFrame(FrameLong, []byte{0x53, 0x01, 0x00})
	bad := append([]byte(nil), good...)
	bad[1] ^= 0x01 // mismatched L bytes

	stream := append(append([]byte{}, bad...), CharSingle)
	events := feedBytes(t, stream)
	var frames int
	for _, ev := range events {
		if !ev.isErr && ev.typ == FrameControl {
			frames++
		}
	}
	if frames != 1 {
		t.Fatalf("control frame lost during resync: %+v", events)
	}
}
