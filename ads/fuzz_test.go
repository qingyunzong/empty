package ads

import (
	"bytes"
	"io"
	"testing"
)

func FuzzUnmarshalFrame(f *testing.F) {
	seeds := [][]byte{
		{0, 0, 0, 0, 4, 0, 0, 0, 0, 0},
		bytes.Repeat([]byte{0xFF}, 64),
		bytes.Repeat([]byte{0x00}, minFrameLen),
	}
	stream, _ := buildMixedStream(f, 5)
	seeds = append(seeds, stream)
	for _, s := range seeds {
		f.Add(s)
	}

	f.Fuzz(func(t *testing.T, data []byte) {
		// Frame decoding must never panic, regardless of input.
		frame, err := UnmarshalFrame(data)
		if err == nil && frame != nil && frame.TCPCommand == CmdAMSCommand {
			// Any successfully decoded frame must re-encode to identical
			// wire bytes (round-trip stability).
			rewire, mErr := frame.MarshalBinary()
			if mErr != nil {
				t.Fatalf("re-marshal failed: %v", mErr)
			}
			if !bytes.Equal(rewire, data) {
				t.Fatalf("round-trip wire bytes differ")
			}
		}

		// Streaming the same bytes must never panic either.
		d := NewDecoder(bytes.NewReader(data))
		for {
			_, derr := d.Next()
			if derr != nil {
				if derr != io.EOF && derr != io.ErrUnexpectedEOF {
					// A typed decode error is expected; just ensure the
					// decoder is now poisoned.
					if _, e2 := d.Next(); e2 != ErrStreamPoisoned {
						t.Fatalf("decoder not poisoned after %v: %v", derr, e2)
					}
				}
				break
			}
		}
	})
}
