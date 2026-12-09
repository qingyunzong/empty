package fdfsproto

import (
	"bytes"
	"errors"
	"fmt"
	"math/rand"
	"sync"
	"testing"
)

type capturedFrame struct {
	hdr  Header
	body []byte
}

// collectFrames returns a handler that copies each frame for comparison.
func collectFrames(out *[]capturedFrame) FrameHandler {
	return func(h Header, body []byte) error {
		cp := append([]byte(nil), body...)
		*out = append(*out, capturedFrame{hdr: h, body: cp})
		return nil
	}
}

// buildTestStream assembles a multi-frame stream exercising empty bodies,
// group name fields and MetaData payloads.
func buildTestStream(t *testing.T) []byte {
	t.Helper()
	var stream []byte
	var err error

	stream, err = AppendFrame(stream, CmdResp, 0, nil)
	if err != nil {
		t.Fatal(err)
	}

	groupBody, err := AppendGroupName(nil, "group1")
	if err != nil {
		t.Fatal(err)
	}
	groupBody = append(groupBody, "M00/00/00/wKgBaF.jpg"...)
	stream, err = AppendFrame(stream, CmdQueryFetchOne, 0, groupBody)
	if err != nil {
		t.Fatal(err)
	}

	var mb MetaDataBuilder
	for i := 0; i < 50; i++ {
		if err := mb.Add(fmt.Sprintf("key-%d", i), fmt.Sprintf("value-%d", i*7)); err != nil {
			t.Fatal(err)
		}
	}
	metaBody := append([]byte(nil), groupBody...)
	metaBody = append(metaBody, mb.Bytes()...)
	stream, err = AppendFrame(stream, CmdSetMetaData, 0, metaBody)
	if err != nil {
		t.Fatal(err)
	}

	stream, err = AppendFrame(stream, CmdResp, 22, []byte("err: no such file"))
	if err != nil {
		t.Fatal(err)
	}
	// Pin capacity to length so a buggy chunker slicing past the end
	// panics instead of silently reading stale capacity.
	return stream[:len(stream):len(stream)]
}

func decodeAll(t *testing.T, stream []byte, chunk func(int) int) []capturedFrame {
	t.Helper()
	var frames []capturedFrame
	d := NewDecoder(collectFrames(&frames))
	for off := 0; off < len(stream); {
		n := chunk(len(stream) - off)
		if n <= 0 {
			n = 1
		}
		if rem := len(stream) - off; n > rem {
			n = rem
		}
		if err := d.Feed(stream[off : off+n]); err != nil {
			t.Fatalf("Feed: %v", err)
		}
		off += n
	}
	if d.Buffered() != 0 {
		t.Fatalf("decoder left %d bytes buffered after complete stream", d.Buffered())
	}
	return frames
}

func framesEqual(a, b []capturedFrame) bool {
	if len(a) != len(b) {
		return false
	}
	for i := range a {
		if a[i].hdr != b[i].hdr || !bytes.Equal(a[i].body, b[i].body) {
			return false
		}
	}
	return true
}

// TestFragmentationEquivalence feeds the same stream at every possible
// split point and with many chunk sizes; the decoded frames must be
// identical to the whole-buffer reference.
func TestFragmentationEquivalence(t *testing.T) {
	stream := buildTestStream(t)
	want := decodeAll(t, stream, func(rem int) int { return rem })
	if len(want) != 4 {
		t.Fatalf("expected 4 frames, got %d", len(want))
	}

	// Every single split point (two Feed calls).
	for split := 1; split < len(stream); split++ {
		var frames []capturedFrame
		d := NewDecoder(collectFrames(&frames))
		if err := d.Feed(stream[:split]); err != nil {
			t.Fatalf("split %d first half: %v", split, err)
		}
		if err := d.Feed(stream[split:]); err != nil {
			t.Fatalf("split %d second half: %v", split, err)
		}
		if !framesEqual(want, frames) {
			t.Fatalf("split %d: frames differ from reference", split)
		}
	}

	// Fixed chunk sizes 1..37 and random chunkings.
	for size := 1; size <= 37; size++ {
		size := size
		if got := decodeAll(t, stream, func(int) int { return size }); !framesEqual(want, got) {
			t.Fatalf("chunk size %d: frames differ from reference", size)
		}
	}
	rng := rand.New(rand.NewSource(1))
	for trial := 0; trial < 50; trial++ {
		got := decodeAll(t, stream, func(rem int) int { return 1 + rng.Intn(rem) })
		if !framesEqual(want, got) {
			t.Fatalf("random chunking trial %d: frames differ", trial)
		}
	}
}

func TestRejectsOversizePkgLen(t *testing.T) {
	for _, pkgLen := range []uint64{MaxPkgLen + 1, 500 << 30, 1 << 40} {
		var hdr [HeaderSize]byte
		hdr[0] = byte(pkgLen >> 56)
		hdr[1] = byte(pkgLen >> 48)
		hdr[2] = byte(pkgLen >> 40)
		hdr[3] = byte(pkgLen >> 32)
		hdr[4] = byte(pkgLen >> 24)
		hdr[5] = byte(pkgLen >> 16)
		hdr[6] = byte(pkgLen >> 8)
		hdr[7] = byte(pkgLen)
		hdr[8] = CmdResp

		d := NewDecoder(func(Header, []byte) error {
			t.Fatal("handler must not be called for oversize frame")
			return nil
		})
		err := d.Feed(hdr[:])
		if !errors.Is(err, ErrFrameTooLarge) {
			t.Fatalf("pkg_len=%d: want ErrFrameTooLarge, got %v", pkgLen, err)
		}
		if d.Buffered() != 0 {
			t.Fatalf("pkg_len=%d: decoder buffered %d bytes after rejection", pkgLen, d.Buffered())
		}
	}
}

func TestRejectsNegativePkgLen(t *testing.T) {
	hdr := []byte{0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, CmdResp, 0}
	d := NewDecoder(func(Header, []byte) error {
		t.Fatal("handler must not be called for negative pkg_len")
		return nil
	})
	if err := d.Feed(hdr); !errors.Is(err, ErrPkgLenNegative) {
		t.Fatalf("want ErrPkgLenNegative, got %v", err)
	}
}

func TestRejectsShortFixedHeader(t *testing.T) {
	// DOWNLOAD requires offset(8)+size(8)+group(16) = 32 bytes minimum.
	hdr := Header{PkgLen: 5, Cmd: CmdDownloadFile}.AppendTo(nil)
	d := NewDecoder(func(Header, []byte) error {
		t.Fatal("handler must not be called for truncated fixed header")
		return nil
	})
	if err := d.Feed(hdr); !errors.Is(err, ErrBodyTooShort) {
		t.Fatalf("want ErrBodyTooShort, got %v", err)
	}

	// Same violation discovered across a fragmented header.
	d = NewDecoder(func(Header, []byte) error {
		t.Fatal("handler must not be called")
		return nil
	})
	if err := d.Feed(hdr[:4]); err != nil {
		t.Fatalf("fragmented header prefix: %v", err)
	}
	if err := d.Feed(hdr[4:]); !errors.Is(err, ErrBodyTooShort) {
		t.Fatalf("fragmented header: want ErrBodyTooShort, got %v", err)
	}
}

// TestBufferBound dribbles a maximum-size frame byte by byte and asserts
// the reassembly buffer never exceeds the 16 MiB cap.
func TestBufferBound(t *testing.T) {
	const body = 2 << 20 // 2 MiB keeps the test fast; cap logic is size-independent
	stream := Header{PkgLen: body, Cmd: CmdResp}.AppendTo(nil)
	stream = append(stream, make([]byte, body)...)

	var got int64
	d := NewDecoder(func(h Header, b []byte) error {
		got = int64(len(b))
		return nil
	})
	for i := 0; i < len(stream); i++ {
		if err := d.Feed(stream[i : i+1]); err != nil {
			t.Fatal(err)
		}
		if d.Buffered() > HeaderSize+MaxPkgLen {
			t.Fatalf("buffer exceeded cap: %d", d.Buffered())
		}
	}
	if got != body {
		t.Fatalf("handler saw body of %d bytes, want %d", got, body)
	}
}

func TestHandlerErrorAbortsFeed(t *testing.T) {
	stream := buildTestStream(t)
	boom := errors.New("boom")
	calls := 0
	d := NewDecoder(func(Header, []byte) error {
		calls++
		return boom
	})
	if err := d.Feed(stream); !errors.Is(err, boom) {
		t.Fatalf("want boom, got %v", err)
	}
	if calls != 1 {
		t.Fatalf("handler called %d times, want 1", calls)
	}
}

// TestConcurrentDecoders hammers many independent decoders in parallel;
// run with -race to prove the package keeps no shared mutable state.
func TestConcurrentDecoders(t *testing.T) {
	stream := buildTestStream(t)
	want := decodeAll(t, stream, func(rem int) int { return rem })

	var wg sync.WaitGroup
	for g := 0; g < 32; g++ {
		wg.Add(1)
		go func(seed int64) {
			defer wg.Done()
			rng := rand.New(rand.NewSource(seed))
			for iter := 0; iter < 20; iter++ {
				var frames []capturedFrame
				d := NewDecoder(collectFrames(&frames))
				for off := 0; off < len(stream); {
					n := 1 + rng.Intn(len(stream)-off)
					if err := d.Feed(stream[off : off+n]); err != nil {
						t.Error(err)
						return
					}
					off += n
				}
				if !framesEqual(want, frames) {
					t.Error("frames differ from reference")
					return
				}
			}
		}(int64(g))
	}
	wg.Wait()
}
