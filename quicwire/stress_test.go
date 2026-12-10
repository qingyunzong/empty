package quicwire

import (
	"bytes"
	"math/rand"
	"sync"
	"testing"
)

// malformedCorpus builds deliberately hostile byte streams: truncated frames,
// reserved type bytes, huge varint length fields, ACK underflows and random
// garbage. Every byte sequence must be handled with an error, never a panic.
func malformedCorpus(seed int64) [][]byte {
	rng := rand.New(rand.NewSource(seed))
	good, _ := MarshalFrame(&CryptoFrame{Offset: 33, Data: []byte("0123456789")})
	goodAck, _ := MarshalFrame(&AckFrame{LargestAcked: 90, FirstAckRange: 5})
	goodNcid, _ := MarshalFrame(&NewConnectionIDFrame{
		Sequence:     3,
		ConnectionID: []byte{1, 2, 3, 4},
	})

	max, _ := AppendVarInt(nil, MaxVarInt)
	bases := [][]byte{
		good, goodAck, goodNcid,
		{0x1f},
		append([]byte{TypeCrypto, 0x00}, max...),
		{TypeAck, 0x40, 0x0b, 0x40, 0x0a, 0x00}, // first range > largest
		{TypeNewConnectionID, 0x00, 0x00, 0x00}, // cid len 0
		{TypeNewConnectionID, 0x00, 0x00, 21},   // cid len > 20
		{TypePathChallenge, 1, 2, 3},            // truncated
		{TypeConnectionClose},                   // everything missing
		{TypeStream | StreamLen, 0x00, 0xff},    // truncated length varint
	}

	var out [][]byte
	for _, b := range bases {
		for cut := 0; cut <= len(b); cut++ {
			out = append(out, append([]byte(nil), b[:cut]...))
		}
	}
	for i := 0; i < 2000; i++ {
		n := rng.Intn(64)
		buf := make([]byte, n)
		rng.Read(buf)
		out = append(out, buf)
	}
	// Splice valid prefixes in front of garbage.
	for i := 0; i < 500; i++ {
		buf := append([]byte(nil), good...)
		junk := make([]byte, rng.Intn(32))
		rng.Read(junk)
		out = append(out, append(buf, junk...))
	}
	return out
}

func TestMalformedStressNoPanic(t *testing.T) {
	corpus := malformedCorpus(0x9000)
	for _, b := range corpus {
		// Packet parser: walk until the buffer is consumed or an error.
		rest := b
		for len(rest) > 0 {
			_, n, err := ParseFrame(rest)
			if err != nil {
				break
			}
			if n <= 0 || n > len(rest) {
				t.Fatalf("parser advanced %d on %d-byte input", n, len(rest))
			}
			rest = rest[n:]
		}

		// Streaming parser with single-byte reads.
		r := NewStreamReader(&slowReader{data: b, step: 1})
		for {
			_, _, err := r.ReadFrame()
			if err != nil {
				break
			}
		}
	}
}

func TestMalformedStressConcurrentRace(t *testing.T) {
	corpus := malformedCorpus(0x9001)
	var wg sync.WaitGroup
	for g := 0; g < 8; g++ {
		wg.Add(1)
		go func(id int) {
			defer wg.Done()
			rng := rand.New(rand.NewSource(int64(id)))
			for i := 0; i < 3000; i++ {
				b := corpus[rng.Intn(len(corpus))]
				r := NewStreamReader(&slowReader{data: b, step: 1 + rng.Intn(5)})
				for {
					_, _, err := r.ReadFrame()
					if err != nil {
						break
					}
				}
			}
		}(g)
	}
	wg.Wait()
}

func TestValidFramesConcurrentRace(t *testing.T) {
	frames := []Frame{
		PingFrame{},
		&MaxDataFrame{MaximumData: 1 << 40},
		&StreamFrame{StreamID: 9, Offset: 128, Data: []byte("race"), Fin: true, LenPresent: true, OffsetPresent: true},
		&AckFrame{LargestAcked: 4242, FirstAckRange: 7, Ranges: []AckRange{{End: 3, AckRange: 1}}},
	}
	var raw bytes.Buffer
	w := NewStreamWriter(&raw)
	for _, f := range frames {
		if _, err := w.WriteFrame(f); err != nil {
			t.Fatal(err)
		}
	}
	packet := append([]byte(nil), raw.Bytes()...)

	var wg sync.WaitGroup
	for g := 0; g < 8; g++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for i := 0; i < 2000; i++ {
				r := NewStreamReader(bytes.NewReader(packet))
				count := 0
				for {
					f, _, err := r.ReadFrame()
					if err != nil {
						break
					}
					if f == nil {
						t.Error("nil frame without error")
						return
					}
					count++
				}
				if count != len(frames) {
					t.Errorf("decoded %d frames, want %d", count, len(frames))
					return
				}
			}
		}()
	}
	wg.Wait()
}
