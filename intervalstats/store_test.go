package intervalstats

import (
	"errors"
	"fmt"
	"testing"
)

func mustAdd(t *testing.T, s *Store, key string, delta int64) uint64 {
	t.Helper()
	v, err := s.Add(key, delta)
	if err != nil {
		t.Fatalf("Add(%q,%d): %v", key, delta, err)
	}
	return v
}

func mustRangeSum(t *testing.T, s *Store, version uint64, lo, hi string, want int64) {
	t.Helper()
	got, err := s.RangeSum(version, lo, hi)
	if err != nil {
		t.Fatalf("RangeSum(v=%d, %q, %q): %v", version, lo, hi, err)
	}
	if got != want {
		t.Fatalf("RangeSum(v=%d, %q, %q) = %d, want %d", version, lo, hi, got, want)
	}
}

func TestBasicRangeSum(t *testing.T) {
	s, err := Open(t.TempDir(), nil)
	if err != nil {
		t.Fatal(err)
	}
	defer s.Close()

	v1 := mustAdd(t, s, "a", 5)
	v2 := mustAdd(t, s, "b", 7)
	v3 := mustAdd(t, s, "a", 3)
	v4 := mustAdd(t, s, "c", -2)

	if v1 != 1 || v2 != 2 || v3 != 3 || v4 != 4 {
		t.Fatalf("versions = %d,%d,%d,%d, want 1,2,3,4", v1, v2, v3, v4)
	}
	mustRangeSum(t, s, v1, "", "", 5)
	mustRangeSum(t, s, v2, "", "", 12)
	mustRangeSum(t, s, v3, "", "", 15)
	mustRangeSum(t, s, v4, "", "", 13)
	mustRangeSum(t, s, v4, "a", "b", 8) // only "a"
	mustRangeSum(t, s, v1, "a", "b", 5) // "a" at v1
	mustRangeSum(t, s, v2, "b", "", 7)  // "b" at v2, unbounded hi
	mustRangeSum(t, s, v4, "x", "z", 0) // empty interval
	mustRangeSum(t, s, v4, "b", "a", 0) // hi <= lo
	mustRangeSum(t, s, 0, "", "", 0)    // version 0 is the empty state

	if got, err := s.Get("a", v1); err != nil || got != 5 {
		t.Fatalf("Get(a, v1) = %d, %v; want 5, nil", got, err)
	}
	if got, err := s.Get("a", v4); err != nil || got != 8 {
		t.Fatalf("Get(a, v4) = %d, %v; want 8, nil", got, err)
	}
	if got, err := s.Get("missing", v4); err != nil || got != 0 {
		t.Fatalf("Get(missing, v4) = %d, %v; want 0, nil", got, err)
	}
	if _, err := s.RangeSum(v4+1, "", ""); !errors.Is(err, ErrVersionFuture) {
		t.Fatalf("future version: err = %v, want ErrVersionFuture", err)
	}
}

func TestReopenPersistence(t *testing.T) {
	dir := t.TempDir()
	s, err := Open(dir, nil)
	if err != nil {
		t.Fatal(err)
	}
	var versions []uint64
	for i := 0; i < 500; i++ {
		versions = append(versions, mustAdd(t, s, fmt.Sprintf("key%03d", i%37), int64(i+1)))
	}
	if err := s.Close(); err != nil {
		t.Fatal(err)
	}
	s2, err := Open(dir, nil)
	if err != nil {
		t.Fatal(err)
	}
	defer s2.Close()
	if got := s2.Version(); got != versions[len(versions)-1] {
		t.Fatalf("Version() = %d, want %d", got, versions[len(versions)-1])
	}
	// Rebuild the model and check every version's total sum.
	vals := map[string]int64{}
	for i, v := range versions {
		key := fmt.Sprintf("key%03d", i%37)
		vals[key] += int64(i + 1)
		if i%41 == 0 || i == len(versions)-1 {
			var want int64
			for _, val := range vals {
				want += val
			}
			mustRangeSum(t, s2, v, "", "", want)
		}
	}
}

func TestPruneSemantics(t *testing.T) {
	dir := t.TempDir()
	s, err := Open(dir, nil)
	if err != nil {
		t.Fatal(err)
	}
	// v1..v6; key "a" touched at v1, v3, v6; key "b" at v2; key "c" at v4.
	mustAdd(t, s, "a", 1) // v1
	mustAdd(t, s, "b", 2) // v2
	mustAdd(t, s, "a", 3) // v3
	mustAdd(t, s, "c", 4) // v4
	mustAdd(t, s, "b", 5) // v5
	mustAdd(t, s, "a", 6) // v6

	if err := s.Prune(4); err != nil {
		t.Fatal(err)
	}
	if got := s.PrunedBelow(); got != 4 {
		t.Fatalf("PrunedBelow() = %d, want 4", got)
	}
	for _, v := range []uint64{0, 1, 2, 3} {
		if _, err := s.RangeSum(v, "", ""); !errors.Is(err, ErrVersionPruned) {
			t.Fatalf("RangeSum(v=%d): err = %v, want ErrVersionPruned", v, err)
		}
		if _, err := s.Get("a", v); !errors.Is(err, ErrVersionPruned) {
			t.Fatalf("Get(a, v=%d): err = %v, want ErrVersionPruned", v, err)
		}
	}
	// At/above the horizon everything stays exact.
	mustRangeSum(t, s, 4, "", "", 10) // a=1+3=4, b=2, c=4
	mustRangeSum(t, s, 5, "", "", 15) // b += 5
	mustRangeSum(t, s, 6, "", "", 21) // a += 6
	mustRangeSum(t, s, 4, "a", "b", 4)
	mustRangeSum(t, s, 6, "a", "b", 10)

	if err := s.Prune(100); !errors.Is(err, ErrInvalidPrune) {
		t.Fatalf("Prune(100): err = %v, want ErrInvalidPrune", err)
	}
	// Prune horizon survives restart.
	if err := s.Close(); err != nil {
		t.Fatal(err)
	}
	s2, err := Open(dir, nil)
	if err != nil {
		t.Fatal(err)
	}
	defer s2.Close()
	if got := s2.PrunedBelow(); got != 4 {
		t.Fatalf("after reopen PrunedBelow() = %d, want 4", got)
	}
	if _, err := s2.RangeSum(3, "", ""); !errors.Is(err, ErrVersionPruned) {
		t.Fatalf("after reopen RangeSum(v=3): err = %v, want ErrVersionPruned", err)
	}
	mustRangeSum(t, s2, 4, "", "", 10)
	mustRangeSum(t, s2, 6, "", "", 21)
}

func TestCompactAndContinue(t *testing.T) {
	dir := t.TempDir()
	s, err := Open(dir, nil)
	if err != nil {
		t.Fatal(err)
	}
	for i := 1; i <= 300; i++ {
		mustAdd(t, s, fmt.Sprintf("k%02d", i%11), 1)
	}
	if err := s.Prune(150); err != nil {
		t.Fatal(err)
	}
	if err := s.Compact(); err != nil {
		t.Fatal(err)
	}
	// Continue writing after compaction.
	for i := 301; i <= 400; i++ {
		mustAdd(t, s, fmt.Sprintf("k%02d", i%11), 1)
	}
	if err := s.Close(); err != nil {
		t.Fatal(err)
	}
	s2, err := Open(dir, nil)
	if err != nil {
		t.Fatal(err)
	}
	defer s2.Close()
	if got := s2.Version(); got != 400 {
		t.Fatalf("Version() = %d, want 400", got)
	}
	if got := s2.PrunedBelow(); got != 150 {
		t.Fatalf("PrunedBelow() = %d, want 150", got)
	}
	if _, err := s2.RangeSum(149, "", ""); !errors.Is(err, ErrVersionPruned) {
		t.Fatalf("RangeSum(149): err = %v, want ErrVersionPruned", err)
	}
	// Total at v=150: 150 increments; at v=400: 400 increments.
	mustRangeSum(t, s2, 150, "", "", 150)
	mustRangeSum(t, s2, 400, "", "", 400)
	mustRangeSum(t, s2, 400, "k00", "k01", 36) // i%11==0 for i in 1..400
}

func TestClosedStore(t *testing.T) {
	s, err := Open(t.TempDir(), nil)
	if err != nil {
		t.Fatal(err)
	}
	mustAdd(t, s, "a", 1)
	if err := s.Close(); err != nil {
		t.Fatal(err)
	}
	if err := s.Close(); err != nil {
		t.Fatalf("double Close: %v", err)
	}
	if _, err := s.Add("b", 1); !errors.Is(err, ErrClosed) {
		t.Fatalf("Add after Close: %v", err)
	}
	if _, err := s.RangeSum(1, "", ""); !errors.Is(err, ErrClosed) {
		t.Fatalf("RangeSum after Close: %v", err)
	}
	if err := s.Prune(1); !errors.Is(err, ErrClosed) {
		t.Fatalf("Prune after Close: %v", err)
	}
}
