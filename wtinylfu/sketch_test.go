package wtinylfu

import "testing"

func TestDoorkeeperFirstVisitSketchUnchanged(t *testing.T) {
	s := newFrequencySketch(1000, 10000)
	h := hashUint(42)

	s.add(h)
	if got := s.estimate(h); got != 1 {
		t.Fatalf("first visit estimate = %d, want 1 (Doorkeeper only)", got)
	}
	for r := 0; r < sketchRows; r++ {
		for _, word := range s.rows[r] {
			if word != 0 {
				t.Fatalf("sketch row %d modified on first visit", r)
			}
		}
	}
	if !s.doorHas(h) {
		t.Fatal("Doorkeeper bit missing after first visit")
	}
}

func TestSketchFrequencyEstimate(t *testing.T) {
	s := newFrequencySketch(1024, 1_000_000)
	hashes := []uint64{hashUint(1), hashUint(2), hashUint(3)}

	for _, h := range hashes {
		s.add(h) // Doorkeeper only
	}
	for i := 0; i < 4; i++ {
		for _, h := range hashes {
			s.add(h)
		}
	}
	for _, h := range hashes {
		if got := s.estimate(h); got != 5 {
			t.Fatalf("estimate = %d, want 5 (4 sketch counts + Doorkeeper)", got)
		}
	}

	if got := s.estimate(hashUint(999_999)); got != 0 {
		t.Fatalf("unseen key estimate = %d, want 0", got)
	}
}

func TestSketchSaturatesAtFifteen(t *testing.T) {
	s := newFrequencySketch(4096, 1_000_000)
	h := hashUint(7)
	for i := 0; i < 100; i++ {
		s.add(h)
	}
	got := s.estimate(h)
	if got > maxCounter+1 { // Doorkeeper may add one on top of saturated rows
		t.Fatalf("estimate %d exceeds saturation bound", got)
	}
	for r := 0; r < sketchRows; r++ {
		idx := s.rowIndex(h, r)
		if c := counterAt(s.rows[r], idx); c != maxCounter {
			t.Fatalf("row %d counter = %d, want 15", r, c)
		}
	}
}

func TestSketchAgingHalvesAndClearsDoorkeeper(t *testing.T) {
	s := newFrequencySketch(256, 20)
	h := hashUint(11)
	for i := 0; i < 10; i++ {
		s.add(h)
	}
	before := s.estimate(h)
	if before < 2 {
		t.Fatalf("pre-aging estimate too low: %d", before)
	}

	// Exhaust the remaining sampling window to force exactly one reset.
	remaining := s.sampleSize - s.size
	for i := int64(0); i < remaining; i++ {
		s.add(hashUint(uint64(10_000 + i)))
	}
	if s.size != 0 {
		t.Fatalf("size after reset = %d, want 0", s.size)
	}
	for _, word := range s.doorkeeper {
		if word != 0 {
			t.Fatal("Doorkeeper not cleared after aging")
		}
	}
	for r := 0; r < sketchRows; r++ {
		idx := s.rowIndex(h, r)
		c := counterAt(s.rows[r], idx)
		rowBefore := before - 1 // estimate includes the Doorkeeper bit
		want := rowBefore / 2
		if c != uint64(want) {
			t.Fatalf("row %d counter after halving = %d, want %d", r, c, want)
		}
	}
}

func TestHalveNibblesIndependently(t *testing.T) {
	word := uint64(0x0123456789abcdef)
	halved := (word >> 1) & 0x7777777777777777
	if halved != 0x0011223344556677 {
		t.Fatalf("halving formula wrong: %016x", halved)
	}
}

func TestHashers(t *testing.T) {
	strHash := StringHasher[string]()
	if strHash("abc") != strHash("abc") || strHash("abc") == strHash("abd") {
		t.Fatal("string hasher unstable or collision-prone")
	}
	intHash := IntegerHasher[int]()
	if intHash(1) != intHash(1) || intHash(1) == intHash(2) {
		t.Fatal("integer hasher unstable")
	}

	genHash := ComparableHasher[struct {
		A int
		B string
	}]()
	k1 := struct {
		A int
		B string
	}{1, "x"}
	k2 := struct {
		A int
		B string
	}{1, "x"}
	k3 := struct {
		A int
		B string
	}{2, "x"}
	if genHash(k1) != genHash(k2) {
		t.Fatal("generic hasher not deterministic for equal keys")
	}
	if genHash(k1) == genHash(k3) {
		t.Fatal("generic hasher collapsed distinct keys")
	}
}
