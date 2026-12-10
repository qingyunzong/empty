package smbd

import (
	"math/rand"
	"testing"
)

// FuzzDecoder feeds adversarial byte strings to decoders in random
// chunkings. It must never panic, block, or overflow the buffer limit;
// any protocol violation must surface as a stable error.
func FuzzDecoder(f *testing.F) {
	valid := buildMixedStream(&testing.T{}, RoleInitiator, 8)
	f.Add([]byte(nil), byte(RoleInitiator))
	f.Add(valid, byte(RoleInitiator))
	f.Add(valid[:len(valid)/2], byte(RoleAcceptor))
	f.Add([]byte{0xff, 0xff, 0xff, 0xff}, byte(RoleAcceptor))
	f.Add(make([]byte, HeaderSize), byte(RoleInitiator))
	f.Fuzz(func(t *testing.T, data []byte, roleByte byte) {
		role := RoleInitiator
		if roleByte%2 == 1 {
			role = RoleAcceptor
		}
		d := NewDecoder(role, WithMaxBuffer(1<<20))
		rng := rand.New(rand.NewSource(int64(len(data))<<8 | int64(roleByte)))
		pos := 0
		for pos < len(data) {
			c := 1 + rng.Intn(len(data)-pos)
			if _, err := d.Feed(data[pos : pos+c]); err != nil {
				break
			}
			pos += c
			if d.Buffered() > 1<<20 {
				t.Fatalf("buffered %d bytes beyond limit", d.Buffered())
			}
		}
		_ = d.Close()
	})
}
