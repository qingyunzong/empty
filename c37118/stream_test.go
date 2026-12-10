package c37118_test

import (
	"bytes"
	"errors"
	"math/rand"
	"reflect"
	"sync"
	"testing"

	"prescreen.local/ps-e76d440f2c/c37118"
)

// mixedStream builds a stream of valid frames interleaved with corruption:
// garbage, a CRC-damaged data frame, bad sync candidates, an undersized
// frame declaration and a truncated tail.
func mixedStream(t *testing.T) []byte {
	t.Helper()
	cfg := mustMarshal(t, testConfig())
	data := mustMarshal(t, testDataFrame())
	hdr := mustMarshal(t, testHeaderFrame())
	cmd := mustMarshal(t, testCommandFrame())
	ext := mustMarshal(t, testExtCommandFrame())

	badCRC := append([]byte(nil), data...)
	badCRC[len(badCRC)/2] ^= 0x5A

	var s []byte
	s = append(s, 0x00, 0x11, 0x22, 0x33) // leading garbage
	s = append(s, cfg...)
	s = append(s, data...)
	s = append(s, badCRC...)
	s = append(s, hdr...)
	s = append(s, 0xAA, 0x55, 0xAA) // invalid sync candidates
	s = append(s, cmd...)
	s = append(s, ext...)
	s = append(s, 0xAA, 0x02, 0x00, 0x08, 0x99) // declared size below minimum
	s = append(s, data...)
	s = append(s, data[:len(data)-5]...) // truncated tail
	return s
}

func randomChunks(data []byte, seed int64) [][]byte {
	rng := rand.New(rand.NewSource(seed))
	var out [][]byte
	for off := 0; off < len(data); {
		n := 1 + rng.Intn(97)
		if n > len(data)-off {
			n = len(data) - off
		}
		out = append(out, data[off:off+n])
		off += n
	}
	return out
}

func TestFragmentationEquivalence(t *testing.T) {
	stream := mixedStream(t)
	ref, err := decodeChunks([][]byte{stream})
	if err != nil {
		t.Fatalf("whole-stream decode: %v", err)
	}
	if len(ref.frames) != 6 {
		t.Fatalf("decoded %d frames, want 6", len(ref.frames))
	}
	if len(ref.rejects) == 0 {
		t.Fatalf("expected rejections for corrupted segments")
	}
	for _, seed := range []int64{1, 7, 42, 1999, 20261210} {
		got, err := decodeChunks(randomChunks(stream, seed))
		if err != nil {
			t.Fatalf("seed %d: %v", seed, err)
		}
		if !reflect.DeepEqual(ref, got) {
			t.Fatalf("seed %d: chunked decode diverges from whole-stream decode", seed)
		}
	}
	got, err := decodeChunks(chunkEvery(stream, 1))
	if err != nil {
		t.Fatalf("byte-wise decode: %v", err)
	}
	if !reflect.DeepEqual(ref, got) {
		t.Fatalf("byte-wise decode diverges from whole-stream decode")
	}
}

var errDiverged = errors.New("concurrent decode diverged")

func TestConcurrentDecoders(t *testing.T) {
	stream := mixedStream(t)
	ref, err := decodeChunks(randomChunks(stream, 9))
	if err != nil {
		t.Fatal(err)
	}
	const workers = 32
	var wg sync.WaitGroup
	errs := make(chan error, workers)
	for w := 0; w < workers; w++ {
		wg.Add(1)
		go func(seed int64) {
			defer wg.Done()
			got, err := decodeChunks(randomChunks(stream, seed))
			if err != nil {
				errs <- err
				return
			}
			if !reflect.DeepEqual(ref, got) {
				errs <- errDiverged
			}
		}(int64(w) + 100)
	}
	wg.Wait()
	close(errs)
	for err := range errs {
		t.Fatal(err)
	}
}

func TestMemoryBound(t *testing.T) {
	t.Run("garbage flood stays tiny", func(t *testing.T) {
		d := c37118.NewDecoder()
		chunk := bytes.Repeat([]byte{0x00, 0x11, 0x22, 0x33}, 8192) // 32 KiB
		for i := 0; i < 256; i++ {                                  // 8 MiB total
			if _, err := d.Write(chunk); err != nil {
				t.Fatalf("write %d: %v", i, err)
			}
			for {
				_, err := d.Next()
				if err == c37118.ErrNeedMoreData {
					break
				}
			}
			if d.Buffered() != 0 {
				t.Fatalf("iter %d: buffered %d bytes of pure garbage", i, d.Buffered())
			}
		}
	})

	t.Run("sticky candidate bounded by max frame", func(t *testing.T) {
		// Valid-looking sync + 65535 size, never completing: the buffer
		// must never grow past one maximum frame plus one write chunk.
		unit := append([]byte{0xAA, 0x21, 0xFF, 0xFF}, make([]byte, 28)...)
		chunk := bytes.Repeat(unit, 1024) // 32 KiB
		d := c37118.NewDecoder()
		limit := c37118.MaxFrameSize + len(chunk)
		for i := 0; i < 64; i++ {
			if _, err := d.Write(chunk); err != nil {
				t.Fatalf("write %d: %v", i, err)
			}
			for {
				_, err := d.Next()
				if err == c37118.ErrNeedMoreData {
					break
				}
			}
			if d.Buffered() > limit {
				t.Fatalf("iter %d: buffered %d > %d", i, d.Buffered(), limit)
			}
		}
	})

	t.Run("small max frame rejects oversize claims", func(t *testing.T) {
		unit := append([]byte{0xAA, 0x21, 0xFF, 0xFF}, make([]byte, 28)...)
		chunk := bytes.Repeat(unit, 128)
		d := c37118.NewDecoder(c37118.WithMaxFrameSize(1024))
		for i := 0; i < 16; i++ {
			if _, err := d.Write(chunk); err != nil {
				t.Fatalf("write %d: %v", i, err)
			}
			for {
				_, err := d.Next()
				if err == c37118.ErrNeedMoreData {
					break
				}
			}
			if d.Buffered() >= 1024+len(chunk) {
				t.Fatalf("iter %d: buffered %d beyond limit", i, d.Buffered())
			}
		}
	})

	t.Run("write beyond buffer limit refused", func(t *testing.T) {
		d := c37118.NewDecoder(c37118.WithMaxBufferBytes(4096))
		if _, err := d.Write(make([]byte, 4097)); err != c37118.ErrBufferFull {
			t.Fatalf("oversize write: %v", err)
		}
		if _, err := d.Write(make([]byte, 4096)); err != nil {
			t.Fatalf("limit-size write: %v", err)
		}
		if _, err := d.Write([]byte{0x00}); err != c37118.ErrBufferFull {
			t.Fatalf("overflow write: %v", err)
		}
	})

	t.Run("default limit is four MiB", func(t *testing.T) {
		if c37118.DefaultMaxBufferBytes > 4<<20 {
			t.Fatalf("default buffer limit %d exceeds 4 MiB", c37118.DefaultMaxBufferBytes)
		}
		d := c37118.NewDecoder()
		if _, err := d.Write(make([]byte, (4<<20)+1)); err != c37118.ErrBufferFull {
			t.Fatalf("write past default limit: %v", err)
		}
	})
}
