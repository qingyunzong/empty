package quicwire

import (
	"bytes"
	"errors"
	"io"
	"testing"
)

func buildStream(t *testing.T, frames []Frame) []byte {
	t.Helper()
	var buf []byte
	for _, f := range frames {
		var err error
		buf, err = AppendFrame(buf, f)
		if err != nil {
			t.Fatal(err)
		}
	}
	return buf
}

func TestStreamReaderFragmented(t *testing.T) {
	frames := []Frame{
		PaddingFrame{},
		PingFrame{},
		&MaxDataFrame{MaximumData: 123456},
		&CryptoFrame{Offset: 7, Data: []byte("fragmented crypto")},
		&AckFrame{LargestAcked: 500, FirstAckRange: 9},
		&ConnectionCloseFrame{Application: true, Code: 7, Reason: []byte("bye")},
		HandshakeDoneFrame{},
	}
	raw := buildStream(t, frames)

	for _, step := range []int{1, 2, 3, 7, 64, 4096} {
		r := NewStreamReader(&slowReader{data: raw, step: step})
		for i, want := range frames {
			got, _, err := r.ReadFrame()
			if err != nil {
				t.Fatalf("step %d frame %d: %v", step, i, err)
			}
			if !framesEqual(got, want) {
				t.Fatalf("step %d frame %d:\n got %#v\n want %#v", step, i, got, want)
			}
		}
		if _, _, err := r.ReadFrame(); !errors.Is(err, io.EOF) {
			t.Fatalf("step %d final err=%v", step, err)
		}
	}
}

func TestStreamReaderUnexpectedEOF(t *testing.T) {
	raw, _ := MarshalFrame(&CryptoFrame{Offset: 1, Data: []byte("abcdef")})
	for cut := 1; cut < len(raw); cut++ {
		r := NewStreamReader(bytes.NewReader(raw[:cut]))
		var err error
		for {
			_, _, err = r.ReadFrame()
			if err != nil {
				break
			}
		}
		if !errors.Is(err, io.ErrUnexpectedEOF) {
			t.Fatalf("cut %d err=%v, want unexpected EOF", cut, err)
		}
	}
}

func TestStreamReaderLenlessStream(t *testing.T) {
	// STREAM | OFF | FIN, no LEN: remainder belongs to this frame.
	sid, _ := AppendVarInt(nil, 3)
	off, _ := AppendVarInt(nil, 64)
	raw := append([]byte{TypeStream | StreamOff | StreamFin}, sid...)
	raw = append(raw, off...)
	raw = append(raw, []byte("until-eof-data")...)

	r := NewStreamReader(&slowReader{data: raw, step: 2})
	f, n, err := r.ReadFrame()
	if err != nil {
		t.Fatal(err)
	}
	sf := f.(*StreamFrame)
	if sf.LenPresent || !sf.Fin || sf.Offset != 64 || string(sf.Data) != "until-eof-data" {
		t.Fatalf("bad lenless stream frame: %#v", sf)
	}
	if n != len(raw) {
		t.Fatalf("consumed %d of %d", n, len(raw))
	}
	if _, _, err := r.ReadFrame(); !errors.Is(err, io.EOF) {
		t.Fatalf("post-drain err=%v", err)
	}
}

func TestStreamReaderFrameBudget(t *testing.T) {
	big := make([]byte, 512)
	raw, _ := MarshalFrame(&CryptoFrame{Offset: 0, Data: big})
	r := NewStreamReaderLimit(bytes.NewReader(raw), 128)
	if _, _, err := r.ReadFrame(); !errors.Is(err, ErrFrameTooLarge) {
		t.Fatalf("budget err=%v", err)
	}

	// Hostile length field far beyond the budget must fail before growing.
	huge, _ := AppendVarInt(nil, uint64(1)<<40)
	hostile := append([]byte{TypeCrypto, 0x00}, huge...)
	r2 := NewStreamReaderLimit(bytes.NewReader(hostile), 1024)
	if _, _, err := r2.ReadFrame(); !errors.Is(err, ErrFrameTooLarge) {
		t.Fatalf("hostile length err=%v", err)
	}
}

func TestStreamReaderPropagatesErrors(t *testing.T) {
	boom := errors.New("boom")
	r := NewStreamReader(errReader{err: boom})
	if _, _, err := r.ReadFrame(); !errors.Is(err, boom) {
		t.Fatalf("reader err=%v", err)
	}
}

func TestStreamWriterRoundTrip(t *testing.T) {
	var buf bytes.Buffer
	w := NewStreamWriter(&buf)
	frames := []Frame{
		PingFrame{},
		&StreamFrame{StreamID: 2, Data: []byte("payload"), Fin: true, LenPresent: true},
		HandshakeDoneFrame{},
	}
	for _, f := range frames {
		if _, err := w.WriteFrame(f); err != nil {
			t.Fatal(err)
		}
	}
	r := NewStreamReader(bytes.NewReader(buf.Bytes()))
	for i, want := range frames {
		got, _, err := r.ReadFrame()
		if err != nil {
			t.Fatalf("frame %d: %v", i, err)
		}
		if !framesEqual(got, want) {
			t.Fatalf("frame %d got %#v want %#v", i, got, want)
		}
	}
	if _, _, err := r.ReadFrame(); !errors.Is(err, io.EOF) {
		t.Fatalf("final err=%v", err)
	}
}

func TestStreamReaderReset(t *testing.T) {
	r := NewStreamReader(bytes.NewReader([]byte{0x1f}))
	if _, _, err := r.ReadFrame(); !errors.Is(err, ErrUnknownFrameType) {
		t.Fatalf("err=%v", err)
	}
	raw, _ := MarshalFrame(PingFrame{})
	r.Reset(bytes.NewReader(raw))
	f, _, err := r.ReadFrame()
	if err != nil || !framesEqual(f, PingFrame{}) {
		t.Fatalf("after reset: f=%#v err=%v", f, err)
	}
}
