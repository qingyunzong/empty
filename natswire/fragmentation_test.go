package natswire

import (
	"math/rand"
	"testing"
)

// TestFragmentationEquivalence proves the parser is a pure function of the
// cumulative byte stream: whole-block, random-split and byte-at-a-time
// feeding yield identical frame sequences, and identical rejection kinds
// and offsets on adversarial inputs.
func TestFragmentationEquivalence(t *testing.T) {
	rng := rand.New(rand.NewSource(20261210))
	stream := buildMixedStream(t, 300)

	baseFrames, baseErr := collect(DefaultConfig(), [][]byte{stream})
	baseSig := frameSignature(t, baseFrames)

	t.Run("byte at a time", func(t *testing.T) {
		chunks := make([][]byte, len(stream))
		for i, b := range stream {
			chunks[i] = []byte{b}
		}
		frames, perr := collect(DefaultConfig(), chunks)
		if !sameSignature(frameSignature(t, frames), baseSig) || !sameError(perr, baseErr) {
			t.Fatal("byte-wise decoding diverged from whole-block decoding")
		}
	})

	t.Run("random splits", func(t *testing.T) {
		for iter := 0; iter < 80; iter++ {
			var chunks [][]byte
			for pos := 0; pos < len(stream); {
				step := rng.Intn(37) + 1
				end := pos + step
				if end > len(stream) {
					end = len(stream)
				}
				chunks = append(chunks, stream[pos:end])
				pos = end
			}
			frames, perr := collect(DefaultConfig(), chunks)
			if !sameSignature(frameSignature(t, frames), baseSig) || !sameError(perr, baseErr) {
				t.Fatalf("iteration %d diverged from whole-block decoding", iter)
			}
		}
	})
}

func TestFragmentationWithAdversarialStreams(t *testing.T) {
	rng := rand.New(rand.NewSource(424242))
	valid := buildMixedStream(t, 60)
	adversarial := [][]byte{
		[]byte("PUB a b 5\r\nhello\r\n"),
		[]byte("HPUB a b 3 6\r\nhdrbody\r\n"),
		[]byte("PUB a b 2\r\nAB"), // missing CRLF -> rejection
		[]byte("SUB a.* g s\r\n"),
		[]byte("PUB a.* b 0\r\n\r\n"), // wildcard rejection
		[]byte("HPUB a b 9 3\r\n"),    // header > total rejection
		[]byte("UNSUB s -2\r\n"),      // negative rejection
		[]byte("INFO {bad}\r\n"),      // JSON rejection
		valid,
	}

	for idx, bad := range adversarial {
		stream := append(append([]byte{}, valid...), bad...)
		baseFrames, baseErr := collect(DefaultConfig(), [][]byte{stream})
		baseSig := frameSignature(t, baseFrames)

		for iter := 0; iter < 25; iter++ {
			var chunks [][]byte
			for pos := 0; pos < len(stream); {
				step := rng.Intn(13) + 1
				end := pos + step
				if end > len(stream) {
					end = len(stream)
				}
				chunks = append(chunks, stream[pos:end])
				pos = end
			}
			frames, perr := collect(DefaultConfig(), chunks)
			if !sameSignature(frameSignature(t, frames), baseSig) {
				t.Fatalf("case %d iter %d: frame sequence diverged", idx, iter)
			}
			if !sameError(perr, baseErr) {
				t.Fatalf("case %d iter %d: rejection diverged", idx, iter)
			}
		}
	}
}

func sameError(a, b *ProtocolError) bool {
	if a == nil || b == nil {
		return a == nil && b == nil
	}
	return a.Kind == b.Kind && a.Offset == b.Offset && a.Op == b.Op
}

func TestStickyFramesAcrossFeeds(t *testing.T) {
	dec := mustDecoder(t, DefaultConfig())
	first := []byte("PU")
	rest := []byte("B subject reply 5\r\nhello\r\nPING\r\n")
	var count int
	if err := dec.Feed(first, func(*Message) { count++ }); err != nil {
		t.Fatalf("partial: %v", err)
	}
	if err := dec.Feed(rest, func(m *Message) { count++ }); err != nil {
		t.Fatalf("rest: %v", err)
	}
	if count != 2 {
		t.Fatalf("count = %d, want 2", count)
	}
	if dec.Buffered() != 0 {
		t.Fatalf("buffered = %d, want 0", dec.Buffered())
	}
}
