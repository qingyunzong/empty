package mcodec

import (
	"bytes"
	"math/rand"
	"testing"
)

func randomBinaryFrame(t *testing.T, rng *rand.Rand) []byte {
	magic := byte(0x80)
	if rng.Intn(2) == 0 {
		magic = 0x81
	}
	opcodes := []byte{
		OpGet, OpSet, OpGetQ, OpGetKQ, OpSetQ, OpDeleteQ, OpGatKQ,
		OpSaslAuth, OpTouch, OpGetMeta, OpSetMetaQ, OpArithMeta,
	}
	opcode := opcodes[rng.Intn(len(opcodes))]
	extras := make([]byte, rng.Intn(9))
	rng.Read(extras)
	key := make([]byte, 1+rng.Intn(16))
	rng.Read(key)
	for i := range key {
		key[i] = byte('a') + key[i]%26
	}
	value := make([]byte, rng.Intn(32))
	rng.Read(value)
	return buildBinaryFrame(t, magic, opcode, uint16(rng.Intn(1024)),
		rng.Uint32(), rng.Uint64(), extras, key, value)
}

func randomMetaFrame(rng *rand.Rand) []byte {
	if rng.Intn(2) == 0 {
		reqs := []string{"mg", "md", "ma", "mn", "me", "de", "ms"}
		reqFlags := []string{"q", "k", "f", "h", "l", "N", "T", "u", "t3600", "O9", "c7", "o5"}
		verb := reqs[rng.Intn(len(reqs))]
		key := []byte("key")
		key = append(key, byte('0'+rng.Intn(10)))
		line := []byte(verb + " ")
		line = append(line, key...)
		var value []byte
		if verb == "ms" {
			value = make([]byte, rng.Intn(12))
			for i := range value {
				value[i] = byte('a' + rng.Intn(26))
			}
			line = append(line, ' ')
			line = append(line, []byte(itoa(len(value)))...)
		}
		n := rng.Intn(4)
		rng.Shuffle(len(reqFlags), func(i, j int) {
			reqFlags[i], reqFlags[j] = reqFlags[j], reqFlags[i]
		})
		for i := 0; i < n; i++ {
			line = append(line, ' ')
			line = append(line, reqFlags[i]...)
		}
		line = append(line, '\r', '\n')
		if verb == "ms" {
			line = append(line, value...)
			line = append(line, '\r', '\n')
		}
		return line
	}
	if rng.Intn(4) == 0 {
		value := make([]byte, rng.Intn(16))
		rng.Read(value)
		for i := range value {
			value[i] = byte('a') + value[i]%26
		}
		line := append([]byte("VA "), []byte(itoa(len(value)))...)
		line = append(line, ' ', 'v')
		line = append(line, []byte(itoa(len(value)))...)
		line = append(line, '\r', '\n')
		line = append(line, value...)
		line = append(line, '\r', '\n')
		return line
	}
	resps := []string{"HD c4 O9 k", "NS", "EX", "MF", "MN", "ME", "EN backend failure"}
	return append([]byte(resps[rng.Intn(len(resps))]), '\r', '\n')
}

func framesSummary(frames []*Frame) []byte {
	var buf bytes.Buffer
	for _, f := range frames {
		if f.Protocol == ProtocolBinary {
			buf.Write(f.Binary.Raw)
		} else {
			buf.Write(f.Meta.Raw)
		}
	}
	return buf.Bytes()
}

// TestRandomSlicingEquivalence feeds one stream using many random segment
// schedules and asserts every schedule reconstructs the identical frame
// sequence, byte for byte.
func TestRandomSlicingEquivalence(t *testing.T) {
	rng := rand.New(rand.NewSource(20261209))
	for iter := 0; iter < 300; iter++ {
		var stream []byte
		// One connection speaks one protocol; alternate across iterations.
		streamIsBinary := iter%2 == 0
		frameCount := 1 + rng.Intn(30)
		for i := 0; i < frameCount; i++ {
			if streamIsBinary {
				stream = append(stream, randomBinaryFrame(t, rng)...)
			} else {
				stream = append(stream, randomMetaFrame(rng)...)
			}
		}

		// Baseline: feed the entire stream in one shot.
		base := NewDecoder(Config{MaxFrameSize: 1 << 20})
		baseFrames := drain(t, base, stream, 1)
		baseSummary := framesSummary(baseFrames)
		if !bytes.Equal(baseSummary, stream) {
			t.Fatalf("iter %d: baseline lost bytes", iter)
		}

		// Several random fragmentation schedules must match the baseline.
		for sched := 0; sched < 8; sched++ {
			d := NewDecoder(Config{MaxFrameSize: 1 << 20})
			var got []*Frame
			pos := 0
			for pos < len(stream) {
				maxSeg := 1 + rng.Intn(9)
				n := rng.Intn(maxSeg) + 1
				if n > len(stream)-pos {
					n = len(stream) - pos
				}
				if _, err := d.Feed(stream[pos : pos+n]); err != nil {
					t.Fatalf("iter %d sched %d feed: %v", iter, sched, err)
				}
				pos += n
				for {
					f, err := d.Next()
					if err == ErrNeedMoreData {
						break
					}
					if err != nil {
						t.Fatalf("iter %d sched %d next: %v", iter, sched, err)
					}
					got = append(got, f.Clone())
				}
			}
			if err := d.Finish(); err != nil {
				t.Fatalf("iter %d sched %d finish: %v", iter, sched, err)
			}
			if len(got) != len(baseFrames) {
				t.Fatalf("iter %d sched %d: frame count %d vs %d",
					iter, sched, len(got), len(baseFrames))
			}
			if !bytes.Equal(framesSummary(got), baseSummary) {
				t.Fatalf("iter %d sched %d: reconstructed bytes diverge", iter, sched)
			}
			for i := range got {
				if got[i].Protocol != baseFrames[i].Protocol {
					t.Fatalf("iter %d frame %d protocol mismatch", iter, i)
				}
			}
		}
	}
}

// TestByteAtATime proves even a one-byte Feed schedule reconstructs frames.
func TestByteAtATime(t *testing.T) {
	rng := rand.New(rand.NewSource(7))
	var stream []byte
	streamIsBinary := true
	for i := 0; i < 40; i++ {
		if streamIsBinary {
			stream = append(stream, randomBinaryFrame(t, rng)...)
		} else {
			stream = append(stream, randomMetaFrame(rng)...)
		}
	}
	d := NewDecoder(Config{MaxFrameSize: 1 << 20})
	count := 0
	for _, c := range stream {
		if _, err := d.Feed([]byte{c}); err != nil {
			t.Fatal(err)
		}
		for {
			f, err := d.Next()
			if err == ErrNeedMoreData {
				break
			}
			if err != nil {
				t.Fatalf("byte feed error: %v", err)
			}
			if f == nil {
				t.Fatal("nil frame")
			}
			count++
		}
	}
	if err := d.Finish(); err != nil {
		t.Fatal(err)
	}
	if count == 0 {
		t.Fatal("no frames decoded")
	}
}

// TestFuzzMalformedNoPanic throws random byte streams at the decoder,
// including adversarial headers, and asserts it only returns errors.
func TestFuzzMalformedNoPanic(t *testing.T) {
	rng := rand.New(rand.NewSource(99))
	for iter := 0; iter < 2000; iter++ {
		size := rng.Intn(128)
		stream := make([]byte, size)
		rng.Read(stream)
		d := NewDecoder(Config{MaxFrameSize: 256})
		func() {
			defer func() {
				if r := recover(); r != nil {
					t.Fatalf("iter %d panic: %v", iter, r)
				}
			}()
			for pos := 0; pos < len(stream); {
				n := 1 + rng.Intn(5)
				if n > len(stream)-pos {
					n = len(stream) - pos
				}
				_, _ = d.Feed(stream[pos : pos+n])
				pos += n
				for {
					f, err := d.Next()
					if err != nil {
						break
					}
					if f != nil {
						_ = f.Clone()
					}
				}
			}
		}()
	}
}

// TestAdversarialUnderflowRandom constructs binary headers whose declared
// key/extras lengths exceed the body under many random combinations.
func TestAdversarialUnderflowRandom(t *testing.T) {
	rng := rand.New(rand.NewSource(31337))
	for iter := 0; iter < 500; iter++ {
		body := make([]byte, rng.Intn(40))
		rng.Read(body)
		wire := make([]byte, binaryHeaderLen+len(body))
		wire[0] = 0x80
		wire[1] = OpSet
		kl := rng.Intn(40)
		el := rng.Intn(40)
		putU16(wire[2:], uint16(kl))
		wire[4] = byte(el)
		putU32(wire[8:], uint32(len(body)))
		copy(wire[binaryHeaderLen:], body)

		d := NewDecoder(Config{MaxFrameSize: 4096})
		_, _ = d.Feed(wire)
		func() {
			defer func() {
				if r := recover(); r != nil {
					t.Fatalf("iter %d panic: %v", iter, r)
				}
			}()
			_, err := d.Next()
			if el+kl > len(body) && err != ErrBinaryBodyUnderflow {
				t.Fatalf("iter %d: expected underflow, got %v (kl=%d el=%d body=%d)",
					iter, err, kl, el, len(body))
			}
		}()
	}
}

func putU16(b []byte, v uint16) {
	b[0] = byte(v >> 8)
	b[1] = byte(v)
}

func putU32(b []byte, v uint32) {
	b[0] = byte(v >> 24)
	b[1] = byte(v >> 16)
	b[2] = byte(v >> 8)
	b[3] = byte(v)
}
