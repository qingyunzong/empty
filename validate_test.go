package tracebatch

import (
	"errors"
	"math/rand"
	"testing"
)

func TestGraphValidatorRandomDifferential(t *testing.T) {
	random := rand.New(rand.NewSource(0x517cc1b727220a95))
	for seed := 0; seed < 3000; seed++ {
		n := 1 + random.Intn(80)
		spans := make([]Span, n)
		for i := 0; i < n; i++ {
			id := uint64(i + 1)
			parent := uint64(0)
			if random.Intn(100) < 82 {
				parent = uint64(random.Intn(n) + 1)
			}
			spans[i] = Span{SpanID: SpanID(id), ParentSpanID: SpanID(parent), StartTime: 1, EndTime: 2}
		}
		random.Shuffle(n, func(i, j int) { spans[i], spans[j] = spans[j], spans[i] })

		expectedCycle := bruteForceCycle(spans)
		err := ValidateBatch(&Batch{Spans: spans})
		actualCycle := errors.Is(err, ErrParentCycle)
		if actualCycle != expectedCycle {
			t.Fatalf("seed %d: cycle mismatch expected=%v actual=%v err=%v spans=%#v", seed, expectedCycle, actualCycle, err, spans)
		}
		if !expectedCycle && err != nil {
			t.Fatalf("seed %d: unexpected validation error %v", seed, err)
		}
	}
}

func bruteForceCycle(spans []Span) bool {
	parents := make(map[uint64]uint64, len(spans))
	for _, span := range spans {
		parents[uint64(span.SpanID)] = uint64(span.ParentSpanID)
	}

	state := make(map[uint64]uint8, len(spans))
	var visit func(uint64) bool
	visit = func(id uint64) bool {
		switch state[id] {
		case 1:
			return true
		case 2:
			return false
		}
		state[id] = 1
		parent, known := parents[id]
		if known && parent != 0 {
			if _, parentIsSpan := parents[parent]; parentIsSpan && visit(parent) {
				return true
			}
		}
		state[id] = 2
		return false
	}

	for _, span := range spans {
		if visit(uint64(span.SpanID)) {
			return true
		}
	}
	return false
}
