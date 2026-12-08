package mcodec

import (
	"bytes"
	"encoding/binary"
	"errors"
	"math/rand"
	"testing"
)

type testHelper interface {
	Helper()
	Fatalf(format string, args ...any)
}

func buildBinaryFrame(t testHelper, magic, opcode byte, vbucketOrStatus uint16, opaque uint32, cas uint64, extras, key, value []byte) []byte {
	t.Helper()
	bodyLen := len(extras) + len(key) + len(value)
	out := make([]byte, binaryHeaderLen+bodyLen)
	out[0] = magic
	out[1] = opcode
	binary.BigEndian.PutUint16(out[2:4], uint16(len(key)))
	out[4] = byte(len(extras))
	out[5] = 0
	binary.BigEndian.PutUint16(out[6:8], vbucketOrStatus)
	binary.BigEndian.PutUint32(out[8:12], uint32(bodyLen))
	binary.BigEndian.PutUint32(out[12:16], opaque)
	binary.BigEndian.PutUint64(out[16:24], cas)
	off := binaryHeaderLen
	off += copy(out[off:], extras)
	off += copy(out[off:], key)
	copy(out[off:], value)
	return out
}

func drain(t *testing.T, d *Decoder, wire []byte, maxSeg int) []*Frame {
	t.Helper()
	var got []*Frame
	for pos := 0; pos < len(wire); {
		n := rand.Intn(maxSeg) + 1
		if n > len(wire)-pos {
			n = len(wire) - pos
		}
		if _, err := d.Feed(wire[pos : pos+n]); err != nil {
			t.Fatalf("feed error at %d: %v", pos, err)
		}
		pos += n
		for {
			f, err := d.Next()
			if errors.Is(err, ErrNeedMoreData) {
				break
			}
			if err != nil {
				t.Fatalf("next error: %v", err)
			}
			got = append(got, f.Clone())
		}
	}
	if err := d.Finish(); err != nil {
		t.Fatalf("finish: %v", err)
	}
	return got
}

func TestBinaryFullFrame(t *testing.T) {
	extras := []byte{0xde, 0xad, 0xbe, 0xef, 0x00, 0x00, 0x0e, 0x10}
	key := []byte("hello")
	value := []byte("world!")
	wire := buildBinaryFrame(t, 0x80, OpSetQ, 77, 0xfeedface, 42, extras, key, value)

	d := NewDecoder(Config{MaxFrameSize: 1024})
	frames := drain(t, d, wire, 3)
	if len(frames) != 1 {
		t.Fatalf("frames=%d want 1", len(frames))
	}
	b := frames[0].Binary
	if b.Kind != KindRequest || b.Opcode != OpSetQ || !IsQuietOpcode(OpSetQ) {
		t.Fatalf("kind/opcode mismatch: %+v", b)
	}
	if b.VBucketID != 77 || b.Opaque != 0xfeedface || b.CAS != 42 {
		t.Fatalf("header mismatch: %+v", b)
	}
	if !bytes.Equal(b.Extras, extras) || !bytes.Equal(b.Key, key) || !bytes.Equal(b.Value, value) {
		t.Fatalf("body mismatch")
	}
	if info, ok := LookupOpcode(OpSetQ); !ok || info.Name != "SETQ" || !info.Quiet {
		t.Fatalf("opcode lookup failed: %+v", info)
	}
}

func TestBinaryResponseStatus(t *testing.T) {
	wire := buildBinaryFrame(t, 0x81, OpGet, StatusKeyNotFound, 9, 0, nil, nil, nil)
	d := NewDecoder(Config{})
	frames := drain(t, d, wire, 2)
	b := frames[0].Binary
	if b.Kind != KindResponse || b.Status != StatusKeyNotFound {
		t.Fatalf("response decode: %+v", b)
	}
	if name, ok := LookupStatus(StatusKeyNotFound); !ok || name != "KEY_NOT_FOUND" {
		t.Fatalf("status lookup: %s %v", name, ok)
	}
}

func TestBinaryBodyUnderflow(t *testing.T) {
	wire := buildBinaryFrame(t, 0x80, OpSet, 0, 0, 0, []byte{1, 2, 3}, []byte("kk"), nil)
	binary.BigEndian.PutUint32(wire[8:12], 4) // body=4 < extras=3+key=2
	d := NewDecoder(Config{})
	_, _ = d.Feed(wire)
	if _, err := d.Next(); !errors.Is(err, ErrBinaryBodyUnderflow) {
		t.Fatalf("want underflow, got %v", err)
	}
}

func TestBinaryFrameLimitAndDeclaredValueNoAlloc(t *testing.T) {
	// Header claims 100 MiB body while only the header is present.
	wire := make([]byte, binaryHeaderLen)
	wire[0] = 0x80
	wire[1] = OpSet
	binary.BigEndian.PutUint32(wire[8:12], 100<<20)
	d := NewDecoder(Config{MaxFrameSize: 1 << 16})
	if _, err := d.Feed(wire); err != nil {
		t.Fatal(err)
	}
	if _, err := d.Next(); !errors.Is(err, ErrFrameTooLarge) {
		t.Fatalf("want frame too large, got %v", err)
	}
	if d.Buffered() != binaryHeaderLen {
		t.Fatalf("buffer should retain only fed bytes, got %d", d.Buffered())
	}
}

func TestBinaryBadMagic(t *testing.T) {
	d := NewDecoder(Config{})
	_, _ = d.Feed([]byte{0x82})
	if _, err := d.Next(); !errors.Is(err, ErrBadMagic) {
		t.Fatalf("got %v", err)
	}
}
