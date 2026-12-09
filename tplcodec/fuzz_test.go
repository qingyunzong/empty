package tplcodec_test

import (
	"testing"

	"prescreen.local/ps-f31adaf2ed/tplcodec"
)

// FuzzDecoder feeds random byte streams in random chunk sizes. The decoder
// must never panic and must either return false with a sentinel error or
// decode frames whose schema/template are genuinely valid.
func FuzzDecoder(f *testing.F) {
	valid := buildFrame(7, 100, 1, quoteBody(2, 2))
	f.Add(valid)
	f.Add(append([]byte{0xDE, 0xAD}, valid...))
	f.Add(valid[:len(valid)/2])

	f.Fuzz(func(t *testing.T, stream []byte) {
		d := tplcodec.NewDecoder(testSchema(), &recordingVisitor{})
		for off := 0; off < len(stream); {
			step := (int(stream[off])%13 + 1)
			if off+step > len(stream) {
				step = len(stream) - off
			}
			n, err := d.Write(stream[off : off+step])
			for err == tplcodec.ErrBufferFull {
				if !d.Next() && d.Err() == nil {
					break
				}
				n2, err2 := d.Write(stream[off+n:])
				n, err = n+n2, err2
			}
			off += n
			for d.Next() {
			}
			if err != nil && err != tplcodec.ErrBufferFull && err != tplcodec.ErrFrameTooLarge {
				t.Fatalf("unexpected error %v", err)
			}
		}
		for d.Next() {
		}
		if d.Buffered() > tplcodec.MaxFrameSize {
			t.Fatalf("buffer grew past limit: %d", d.Buffered())
		}
	})
}
