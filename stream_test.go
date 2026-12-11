package cyphal

import (
	"bytes"
	"errors"
	"math/rand"
	"testing"
)

func makeFrameStream(t *testing.T, frames []Frame) []byte {
	t.Helper()
	var stream []byte
	for _, f := range frames {
		var err error
		stream, err = AppendFrame(stream, f)
		if err != nil {
			t.Fatal(err)
		}
	}
	return stream
}

func collectFedFrames(t *testing.T, d *StreamDecoder, stream []byte, chunk func(int) int) []Frame {
	t.Helper()
	var got []Frame
	for len(stream) > 0 {
		n := chunk(len(stream))
		if n < 1 || n > len(stream) {
			t.Fatalf("bad chunk %d for %d bytes", n, len(stream))
		}
		err := d.FeedFunc(stream[:n], func(f Frame) error {
			got = append(got, cloneFrame(f))
			return nil
		})
		if err != nil {
			t.Fatal(err)
		}
		stream = stream[n:]
	}
	if err := d.Finish(); err != nil {
		t.Fatal(err)
	}
	return got
}

func framesEqual(a, b []Frame) bool {
	if len(a) != len(b) {
		return false
	}
	for i := range a {
		if a[i].CANID != b[i].CANID || !bytes.Equal(a[i].Data, b[i].Data) {
			return false
		}
	}
	return true
}

func TestStreamFeedEquivalence(t *testing.T) {
	e := mustEncoder(t, 8, CRCTrailer)
	frames := mustEncode(t, e, 0x1A2B3, 27, bytes.Repeat([]byte("fragment-me!"), 40))
	stream := makeFrameStream(t, frames)

	d, err := NewStreamDecoder(8)
	if err != nil {
		t.Fatal(err)
	}
	whole, err := d.Feed(stream)
	if err != nil {
		t.Fatal(err)
	}
	if !framesEqual(whole, frames) {
		t.Fatal("whole feed mismatch")
	}

	d.Reset()
	random := collectFedFrames(t, d, stream, func(left int) int {
		max := left
		if max > 13 {
			max = 13
		}
		return 1 + rand.Intn(max)
	})
	if !framesEqual(random, frames) {
		t.Fatal("random feed mismatch")
	}

	d.Reset()
	bytewise := collectFedFrames(t, d, stream, func(int) int { return 1 })
	if !framesEqual(bytewise, frames) {
		t.Fatal("byte-wise feed mismatch")
	}
}

func TestStreamDecoderTruncationAndReset(t *testing.T) {
	e := mustEncoder(t, 8, CRCTrailer)
	frames := mustEncode(t, e, 0x10, 1, []byte("0123456789abcdef"))
	stream := makeFrameStream(t, frames)

	d, _ := NewStreamDecoder()
	if _, err := d.Feed(stream[:len(stream)-1]); err != nil {
		t.Fatal(err)
	}
	if !errors.Is(d.Finish(), ErrStreamTruncated) {
		t.Fatalf("Finish error = %v", d.Finish())
	}
	d.Reset()
	got, err := d.Feed(stream)
	if err != nil {
		t.Fatal(err)
	}
	if !framesEqual(got, frames) {
		t.Fatal("feed after reset mismatch")
	}
}

func TestReadFrameErrors(t *testing.T) {
	if _, _, err := ReadFrame(nil); !errors.Is(err, ErrStreamTruncated) {
		t.Fatalf("empty error = %v", err)
	}
	if _, _, err := ReadFrame([]byte{1, 2, 3, 4}); !errors.Is(err, ErrStreamTruncated) {
		t.Fatalf("short header error = %v", err)
	}
	badID := []byte{0, 0, 0, 0x20, 1, 0xC0}
	if _, _, err := ReadFrame(badID); !errors.Is(err, ErrInvalidCANID) {
		t.Fatalf("bad ID error = %v", err)
	}
	if _, _, err := ReadFrame([]byte{1, 0, 0, 0, 0}); !errors.Is(err, ErrStreamInvalid) {
		t.Fatalf("DLC zero error = %v", err)
	}
	if _, _, err := ReadFrame([]byte{1, 0, 0, 0, 65}); !errors.Is(err, ErrStreamInvalid) {
		t.Fatalf("DLC 65 error = %v", err)
	}
	if _, _, err := ReadFrame([]byte{1, 0, 0, 0, 8, 0xC0}); !errors.Is(err, ErrStreamTruncated) {
		t.Fatalf("short data error = %v", err)
	}
}

func TestStreamDecoderRejectsInvalidHeader(t *testing.T) {
	d, _ := NewStreamDecoder(8)
	if _, err := d.Feed([]byte{0, 0, 0, 0x20, 1, 0xC0}); !errors.Is(err, ErrInvalidCANID) {
		t.Fatalf("bad CAN ID error = %v", err)
	}
	if _, err := d.Feed([]byte{0, 0, 0, 0, 0}); !errors.Is(err, ErrStreamInvalid) {
		t.Fatalf("DLC zero error = %v", err)
	}
	if _, err := d.Feed([]byte{0, 0, 0, 0, 9}); !errors.Is(err, ErrStreamInvalid) {
		t.Fatalf("DLC over limit error = %v", err)
	}
}

func TestAppendFrameValidation(t *testing.T) {
	if _, err := AppendFrame(nil, Frame{CANID: MaxCANID + 1, Data: []byte{0xC0}}); !errors.Is(err, ErrInvalidCANID) {
		t.Fatalf("bad CAN ID error = %v", err)
	}
	if _, err := AppendFrame(nil, Frame{CANID: 1}); !errors.Is(err, ErrEmptyFrame) {
		t.Fatalf("empty error = %v", err)
	}
	if _, err := AppendFrame(nil, Frame{CANID: 1, Data: make([]byte, 65)}); !errors.Is(err, ErrFrameTooLarge) {
		t.Fatalf("oversized error = %v", err)
	}
}
