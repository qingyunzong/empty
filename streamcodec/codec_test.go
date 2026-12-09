package streamcodec

import (
	"bytes"
	"errors"
	"reflect"
	"sync"
	"testing"
)

func testFrames(t *testing.T) []Frame {
	t.Helper()
	did, err := ParseDisplayID(buildDisplayID(t))
	if err != nil {
		t.Fatalf("parse displayid: %v", err)
	}
	return []Frame{
		{Kind: KindDisplayID, DisplayID: did},
		{Kind: KindSPD, SPD: buildSPD(t)},
		{Kind: KindDisplayID, DisplayID: did},
	}
}

func buildStream(t *testing.T, frames []Frame) []byte {
	t.Helper()
	var stream []byte
	var err error
	for _, f := range frames {
		stream, err = AppendFrame(stream, f)
		if err != nil {
			t.Fatalf("append frame: %v", err)
		}
	}
	return stream
}

func drainAll(t *testing.T, d *Decoder) []*Frame {
	t.Helper()
	var out []*Frame
	for {
		f, err := d.Next()
		if errors.Is(err, ErrNeedMoreData) {
			return out
		}
		if err != nil {
			t.Fatalf("next: %v", err)
		}
		out = append(out, f)
	}
}

func TestStreamSplitEquivalence(t *testing.T) {
	frames := testFrames(t)
	stream := buildStream(t, frames)

	// Reference: decode the whole stream in one Write.
	full := NewDecoder()
	full.Write(stream)
	ref := drainAll(t, full)
	if len(ref) != len(frames) {
		t.Fatalf("decoded %d frames, want %d", len(ref), len(frames))
	}

	// Byte-by-byte and assorted chunk sizes must decode identically.
	for _, step := range []int{1, 2, 3, 7, 64, 1024} {
		d := NewDecoder()
		var got []*Frame
		for i := 0; i < len(stream); i += step {
			end := i + step
			if end > len(stream) {
				end = len(stream)
			}
			d.Write(stream[i:end])
			for {
				f, err := d.Next()
				if errors.Is(err, ErrNeedMoreData) {
					break
				}
				if err != nil {
					t.Fatalf("step %d: %v", step, err)
				}
				got = append(got, f)
			}
		}
		if d.Buffered() != 0 {
			t.Fatalf("step %d: %d bytes left buffered", step, d.Buffered())
		}
		if !reflect.DeepEqual(got, ref) {
			t.Fatalf("step %d: decoded frames differ from reference", step)
		}
	}
}

func TestStreamRoundTrip(t *testing.T) {
	frames := testFrames(t)
	stream := buildStream(t, frames)
	d := NewDecoder()
	d.Write(stream)
	got := drainAll(t, d)

	reserialized, err := AppendFrame(nil, *got[0])
	if err != nil {
		t.Fatalf("remarshal: %v", err)
	}
	if !bytes.Equal(reserialized, stream[:len(reserialized)]) {
		t.Fatalf("byte-exact round trip failed")
	}
}

func TestStreamErrorRecovery(t *testing.T) {
	frames := testFrames(t)
	stream := buildStream(t, frames)

	// Corrupt the checksum of the first DisplayID frame, keeping the
	// header intact so framing stays aligned.
	didLen := int(stream[1]) | int(stream[2])<<8
	stream[headerSize+didLen-1] ^= 0x5A

	d := NewDecoder()
	d.Write(stream)
	if _, err := d.Next(); !errors.Is(err, ErrChecksum) {
		t.Fatalf("want ErrChecksum, got %v", err)
	}
	rest := drainAll(t, d)
	if len(rest) != len(frames)-1 {
		t.Fatalf("decoded %d frames after error, want %d", len(rest), len(frames)-1)
	}
	if rest[0].Kind != KindSPD {
		t.Fatalf("frame after error: kind %v, want SPD", rest[0].Kind)
	}
}

func TestStreamUnknownKind(t *testing.T) {
	d := NewDecoder()
	d.Write([]byte{0x7F, 0x01, 0x00, 0x00})
	if _, err := d.Next(); !errors.Is(err, ErrUnknownKind) {
		t.Fatalf("want ErrUnknownKind, got %v", err)
	}
}

func TestStreamFrameTooLarge(t *testing.T) {
	d := NewDecoder()
	d.SetMaxPayload(16)
	d.Write([]byte{byte(KindSPD), 0x00, 0x04}) // declares 1024
	if _, err := d.Next(); !errors.Is(err, ErrFrameTooLarge) {
		t.Fatalf("want ErrFrameTooLarge, got %v", err)
	}
}

func TestConcurrentParseEncode(t *testing.T) {
	didRaw := buildDisplayID(t)
	spdRaw := buildSPD(t).Bytes()
	stream := buildStream(t, testFrames(t))

	var wg sync.WaitGroup
	for g := 0; g < 8; g++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for i := 0; i < 200; i++ {
				d, err := ParseDisplayID(didRaw)
				if err != nil {
					t.Errorf("parse displayid: %v", err)
					return
				}
				if _, err := d.Marshal(); err != nil {
					t.Errorf("marshal displayid: %v", err)
					return
				}
				if _, err := ParseSPD(spdRaw); err != nil {
					t.Errorf("parse spd: %v", err)
					return
				}
				dec := NewDecoder()
				dec.Write(stream)
				for {
					if _, err := dec.Next(); err != nil {
						if !errors.Is(err, ErrNeedMoreData) {
							t.Errorf("decode: %v", err)
						}
						break
					}
				}
			}
		}()
	}
	wg.Wait()
}
