package mcodec

import (
	"sync"
	"testing"
)

// TestConcurrentDecoders exercises many goroutine-local Decoders in parallel
// under the race detector, mirroring a per-connection proxy worker pool.
func TestConcurrentDecoders(t *testing.T) {
	const workers = 32
	var wg sync.WaitGroup

	binaryWire := buildBinaryFrame(t, 0x80, OpGetKQ, 1, 7, 0,
		[]byte{0, 0, 0, 60}, []byte("key"), []byte("value"))
	metaWire := []byte("mg key k v5 O1 q\r\nHD c9 O1 k\r\n")

	for w := 0; w < workers; w++ {
		wg.Add(1)
		go func(id int) {
			defer wg.Done()
			wire := binaryWire
			if id%2 == 0 {
				wire = metaWire
			}
			for round := 0; round < 200; round++ {
				d := NewDecoder(Config{MaxFrameSize: 1 << 16})
				pos := 0
				for pos < len(wire) {
					n := 1 + (id+round)%4
					if n > len(wire)-pos {
						n = len(wire) - pos
					}
					if _, err := d.Feed(wire[pos : pos+n]); err != nil {
						t.Errorf("feed: %v", err)
						return
					}
					pos += n
					if _, err := d.Next(); err == nil {
						// frame complete
					} else if err != ErrNeedMoreData {
						t.Errorf("next: %v", err)
						return
					}
				}
				if err := d.Finish(); err != nil {
					t.Errorf("finish: %v", err)
					return
				}
				d.Reset()
			}
		}(w)
	}
	wg.Wait()
}

// TestSyncPoolReuse confirms Decoders can be recycled through a sync.Pool
// without cross-connection state leakage.
func TestSyncPoolReuse(t *testing.T) {
	pool := &sync.Pool{
		New: func() any { return NewDecoder(Config{MaxFrameSize: 1 << 16}) },
	}
	wire := []byte("mg key k q\r\n")
	for i := 0; i < 500; i++ {
		d := pool.Get().(*Decoder)
		d.Reset()
		if _, err := d.Feed(wire); err != nil {
			t.Fatal(err)
		}
		f, err := d.Next()
		if err != nil || string(f.Meta.Key) != "key" {
			t.Fatalf("pool decode: %v %+v", err, f)
		}
		if err := d.Finish(); err != nil {
			t.Fatal(err)
		}
		pool.Put(d)
	}
}
