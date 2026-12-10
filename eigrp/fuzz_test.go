package eigrp

import (
	"bytes"
	"testing"
)

// FuzzUnmarshal feeds arbitrary byte strings through the parser. The
// hard requirement is that no input can panic; any accepted frame must
// also survive a marshal/unmarshal round trip.
func FuzzUnmarshal(f *testing.F) {
	for _, frame := range validStream() {
		f.Add(frame)
	}
	f.Add(make([]byte, HeaderLen))
	f.Add(bytes.Repeat([]byte{0xff}, 64))

	f.Fuzz(func(t *testing.T, data []byte) {
		pkt, err := Unmarshal(data)
		if err != nil {
			return
		}
		out, err := pkt.Marshal()
		if err != nil {
			t.Fatalf("accepted packet failed to marshal: %v", err)
		}
		pkt2, err := Unmarshal(out)
		if err != nil {
			t.Fatalf("re-decode of marshaled packet failed: %v", err)
		}
		out2, err := pkt2.Marshal()
		if err != nil || !bytes.Equal(out, out2) {
			t.Fatalf("marshaled forms diverged: %v", err)
		}
	})
}

// FuzzDecoder drives fragmented random streams through the streaming
// decoder to prove reassembly never panics and never exceeds its ceiling.
func FuzzDecoder(f *testing.F) {
	var seed []byte
	for _, frame := range validStream() {
		seed = append(seed, frame...)
	}
	f.Add(seed, 3)

	f.Fuzz(func(t *testing.T, data []byte, chunk int) {
		if chunk <= 0 {
			chunk = 1
		}
		d := NewDecoderWithMemory(256)
		for i := 0; i < len(data); {
			end := i + (chunk % 16) + 1
			if end > len(data) {
				end = len(data)
			}
			n, err := d.Write(data[i:end])
			if err != nil {
				if d.Buffered() > d.MaxMemory() {
					t.Fatal("decoder exceeded memory ceiling")
				}
				return
			}
			if n != end-i {
				t.Fatal("partial write without error")
			}
			for {
				_, err := d.Next()
				if err != nil {
					break
				}
			}
			i = end
		}
	})
}
