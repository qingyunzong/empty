package binlog

import (
	"math/rand"
	"testing"
)

func feedMalformed(data []byte, chunk int) {
	if chunk < 1 {
		chunk = 1
	}
	d := NewDecoder()
	for off := 0; off < len(data); {
		end := off + chunk
		if end > len(data) {
			end = len(data)
		}
		events, err := d.Feed(data[off:end])
		for _, ev := range events {
			if ev.GetHeader().Size != uint32(len(ev.RawBytes())) {
				panic("event size mismatch")
			}
		}
		if err != nil {
			return
		}
		off = end
	}
}

func TestMalformedMutationPressure(t *testing.T) {
	data := buildValidStream(t)
	for n := 0; n <= len(data); n++ {
		feedMalformed(data[:n], 1+n%13)
	}
	for i := 0; i < len(data); i++ {
		for _, v := range []byte{0x00, 0xff, data[i] ^ 0x80} {
			mutated := append([]byte(nil), data...)
			mutated[i] = v
			feedMalformed(mutated, 1+i%17)
		}
	}
	rng := rand.New(rand.NewSource(1))
	for i := 0; i < 2000; i++ {
		mutated := append([]byte(nil), data...)
		for j := 0; j < 1+rng.Intn(8); j++ {
			mutated[rng.Intn(len(mutated))] = byte(rng.Intn(256))
		}
		if rng.Intn(4) == 0 {
			mutated = mutated[:rng.Intn(len(mutated)+1)]
		}
		feedMalformed(mutated, 1+rng.Intn(23))
	}
}
