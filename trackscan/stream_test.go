package trackscan

import (
	"encoding/binary"
	"errors"
	"fmt"
	"math/rand"
	"testing"
)

func TestParseContainer(t *testing.T) {
	t1 := buildTrack([]byte{0x90, 0x40, 0x7f}, []byte{0x41, 0x20})
	t2 := buildTrack([]byte{0xC0, 0x05})
	stream := buildContainer(map[uint32][]byte{1: t1, 2: t2}, []uint32{1, 2})

	for _, chunk := range []int{1, 3, 8, 17, 128} {
		s := NewStreamScanner()
		err := feedStreamFragments(s, stream, chunk)
		if !errors.Is(err, ErrDone) {
			t.Fatalf("chunk=%d expected ErrDone, got %v", chunk, err)
		}
		events := s.Events()
		if len(events) != 3+2 { // t1: note + implicit + EOT; t2: program + EOT
			t.Fatalf("chunk=%d event count wrong: %d", chunk, len(events))
		}
		if len(s.Violations()) != 0 {
			t.Fatalf("chunk=%d unexpected violations: %+v", chunk, s.Violations())
		}
		var ids []uint32
		for _, ev := range events {
			if ev.IsEndOfTrack() {
				ids = append(ids, ev.TrackID)
			}
		}
		if len(ids) != 2 || ids[0] != 1 || ids[1] != 2 {
			t.Fatalf("EOT track ordering wrong: %v", ids)
		}
	}
}

func TestParseOneShot(t *testing.T) {
	t1 := buildTrack()
	stream := buildContainer(map[uint32][]byte{4: t1}, []uint32{4})
	events, violations := Parse(stream)
	if len(violations) != 0 || len(events) != 1 || !events[0].IsEndOfTrack() {
		t.Fatalf("one-shot Parse wrong: events=%+v violations=%+v", events, violations)
	}
}

func TestContainerBadMagic(t *testing.T) {
	_, violations := Parse([]byte("XXXX" + "\x00\x01\x00\x00"))
	if len(violations) != 1 || violations[0].Code != CodeContainer {
		t.Fatalf("bad magic not reported: %+v", violations)
	}
}

func TestContainerBadVersion(t *testing.T) {
	stream := append([]byte("DSTS"), binary.BigEndian.AppendUint16(nil, 99)...)
	stream = binary.BigEndian.AppendUint16(stream, 0)
	_, violations := Parse(stream)
	if len(violations) != 1 || violations[0].Code != CodeContainer ||
		violations[0].Declared != 99 {
		t.Fatalf("version check wrong: %+v", violations)
	}
}

func TestContainerTruncatedFraming(t *testing.T) {
	s := NewStreamScanner()
	_ = s.Feed([]byte("DSTS\x00\x01\x00")) // header cut short
	err := s.Feed(nil)
	if !errors.Is(err, ErrDone) {
		t.Fatalf("expected termination, got %v", err)
	}
	var found bool
	for _, v := range s.Violations() {
		if v.Code == CodeTruncatedInput {
			found = true
		}
	}
	if !found {
		t.Fatalf("framing truncation missing: %+v", s.Violations())
	}
}

func TestInnerTrackViolationSurfaces(t *testing.T) {
	// Track payload starts with an illegal implicit-status byte.
	payload := append(encodeVLQ(nil, 0), 0x30)
	payload = append(payload, buildTrack()...)
	stream := buildContainer(map[uint32][]byte{8: payload}, []uint32{8})
	events, violations := Parse(stream)
	var found bool
	for _, v := range violations {
		if v.Code == CodeImplicitStatus && v.TrackID == 8 {
			found = true
		}
	}
	if !found {
		t.Fatalf("inner violation lost at container layer: %+v", violations)
	}
	if len(events) != 1 || !events[0].IsEndOfTrack() {
		t.Fatalf("container should still finish track: %+v", events)
	}
}

func TestContainerTrailingBytes(t *testing.T) {
	t1 := buildTrack()
	stream := buildContainer(map[uint32][]byte{1: t1}, []uint32{1})
	stream = append(stream, 0xDE, 0xAD)
	s := NewStreamScanner()
	err := feedStreamFragments(s, stream, 5)
	if !errors.Is(err, ErrDone) {
		t.Fatalf("expected ErrDone, got %v", err)
	}
	var found bool
	for _, v := range s.Violations() {
		if v.Code == CodeContainer && v.Declared == 2 {
			found = true
		}
	}
	if !found {
		t.Fatalf("trailing container bytes not reported: %+v", s.Violations())
	}
}

// TestConcurrentMalformedFuzz hammers both parser layers from many
// goroutines under the race detector with random hostile byte streams.
// A panic in any goroutine fails the run; the shared concurrent Recorder
// additionally exercises synchronized interception.
func TestConcurrentMalformedFuzz(t *testing.T) {
	const goroutines = 64
	const iterations = 200
	shared := NewRecorder(true)
	pool := NewScannerPool(0, 0, WithInterceptor(shared))

	errCh := make(chan error, goroutines)
	done := make(chan struct{})
	for g := 0; g < goroutines; g++ {
		go func(seed int64) {
			defer func() {
				if r := recover(); r != nil {
					errCh <- fmt.Errorf("goroutine panic: %v", r)
				}
				done <- struct{}{}
			}()
			rng := rand.New(rand.NewSource(seed))
			for i := 0; i < iterations; i++ {
				parseRandomSample(rng, pool)
			}
		}(int64(g)*1000003 + 17)
	}
	for g := 0; g < goroutines; g++ {
		<-done
	}
	close(errCh)
	for err := range errCh {
		t.Fatalf("panic under concurrent malformed input: %v", err)
	}
	if len(shared.Events()) == 0 && len(shared.Violations()) == 0 {
		t.Fatal("shared interceptor recorded nothing")
	}
}

func parseRandomSample(rng *rand.Rand, pool *ScannerPool) {
	n := rng.Intn(512)
	data := make([]byte, n)
	randomBytes(rng, data)

	// Bias roughly half the samples toward the three headline defects.
	switch rng.Intn(6) {
	case 0:
		data = append(encodeVLQ(data[:0], 0), 0x3C, 0x7F)
		data = append(data, randomHostileTail(rng)...)
	case 1:
		data = append([]byte{0x81, 0x80, 0x80, 0x80, byte(rng.Intn(256))}, randomHostileTail(rng)...)
	case 2:
		data = append([]byte{0x00, 0xF0, 0xFF, 0x7F}, data...)
	}

	if rng.Intn(2) == 0 {
		// Container path (may itself be malformed; that must stay safe).
		ss := NewStreamScanner()
		_ = feedStreamFragments(ss, data, 1+rng.Intn(9))
		ss.Reset()
		return
	}

	s := pool.Get()
	defer pool.Put(s)
	chunk := 1 + rng.Intn(13)
	_ = feedFragments(s, data, chunk)
	// Reading the outputs under the race detector is part of the check.
	_ = len(s.Events())
	_ = len(s.Violations())
}

func randomHostileTail(rng *rand.Rand) []byte {
	tail := make([]byte, rng.Intn(64))
	randomBytes(rng, tail)
	return tail
}

func FuzzScanner(f *testing.F) {
	f.Add([]byte{0x00, 0x90, 0x40, 0x7f}, 3, 1)
	f.Add([]byte{0x00, 0x30, 0x00, 0x81, 0x80, 0x80, 0x80, 0x00}, 2, 0)
	f.Add(buildTrack([]byte{0xF0, 0x02, 0xAA, 0xBB}), 1, 1)
	f.Fuzz(func(t *testing.T, data []byte, chunk int, bounded int) {
		if chunk <= 0 {
			chunk = 1
		}
		if chunk > 64 {
			chunk = 64
		}
		physical := 0
		if bounded&1 == 1 {
			physical = len(data)
		}
		s := NewScanner(uint32(bounded), physical)
		if r := feedFragments(s, data, chunk); r != nil && !errors.Is(r, ErrDone) {
			if len(s.Violations()) == 0 {
				t.Fatalf("error without violation: %v", r)
			}
		}
		// Determinism: one-shot parse must yield identical output.
		s2 := NewScanner(uint32(bounded), physical)
		if err := s2.Feed(data); err != nil && !errors.Is(err, ErrDone) {
			t.Fatalf("one-shot feed failed: %v", err)
		}
		_ = s2.Feed(nil)
		if len(s.Events()) != len(s2.Events()) || len(s.Violations()) != len(s2.Violations()) {
			t.Fatalf("fragmented vs one-shot mismatch")
		}
	})
}

func FuzzStream(f *testing.F) {
	t1 := buildTrack([]byte{0x90, 0x10, 0x20})
	f.Add(buildContainer(map[uint32][]byte{1: t1}, []uint32{1}), 4)
	f.Fuzz(func(t *testing.T, data []byte, chunk int) {
		if chunk <= 0 {
			chunk = 1
		}
		if chunk > 128 {
			chunk = 128
		}
		s := NewStreamScanner()
		if r := feedStreamFragments(s, data, chunk); r != nil && !errors.Is(r, ErrDone) {
			// Every non-ErrDone error must be paired with a structured
			// violation; an undocumented error means the contract broke.
			if len(s.Violations()) == 0 {
				t.Fatalf("error without violation: %v", r)
			}
		}
		_ = s.Events()
		_ = s.Violations()
	})
}
