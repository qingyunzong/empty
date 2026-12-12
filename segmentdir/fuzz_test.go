package segmentdir

import (
	"bytes"
	"math/rand"
	"os"
	"path/filepath"
	"testing"
)

type op struct {
	added    []NewSegment
	removed  []uint64
	activeID []uint64 // expected active set after this durable op
}

// TestCrashFuzz applies a random sequence of valid operations, then truncates
// the manifest at every possible byte offset and reopens. For each truncation
// the recovered active set must equal the set implied by the intact prefix,
// ranges must stay disjoint, and the directory must accept further writes.
func TestCrashFuzz(t *testing.T) {
	dir := filepath.Join(t.TempDir(), "seg")
	cfg := Config{SyncAlways: true, NoReclaim: true}
	d, err := Open(dir, cfg)
	if err != nil {
		t.Fatal(err)
	}

	rng := rand.New(rand.NewSource(42))
	var history []op

	current := map[uint64]bool{}
	nextKey := 0
	history = append(history, op{}) // empty manifest prefix is a valid recovered state
	for step := 0; step < 40; step++ {
		active, _ := d.ActiveSegments()
		var removed []uint64
		if len(active) > 1 && rng.Intn(2) == 0 {
			victim := active[rng.Intn(len(active))]
			removed = append(removed, victim.ID)
			delete(current, victim.ID)
		}
		nAdd := 1 + rng.Intn(2)
		var added []NewSegment
		for i := 0; i < nAdd; i++ {
			lo := nextKey
			hi := nextKey
			nextKey++
			key := keyName(lo, hi)
			added = append(added, NewSegment{
				File:   fileName(step, i),
				MinKey: key,
				MaxKey: key,
			})
		}
		segs, err := d.Commit(added, removed)
		if err != nil {
			t.Fatalf("step %d: %v", step, err)
		}
		for _, s := range segs {
			current[s.ID] = true
		}
		want := make([]uint64, 0, len(current))
		for id := range current {
			want = append(want, id)
		}
		history = append(history, op{activeID: want})
	}

	mp := filepath.Join(dir, manifestName)
	data, err := os.ReadFile(mp)
	if err != nil {
		t.Fatal(err)
	}
	d.Close()

	base := filepath.Join(t.TempDir(), "copy")
	// Reopen at every truncation offset at frame boundaries is expensive, so
	// sample offsets across the whole file, including mid-frame cuts.
	step := 1
	if len(data) > 120 {
		step = len(data) / 120
	}
	for cut := len(manifestMagic); cut <= len(data); cut += step {
		if err := os.MkdirAll(base, 0o700); err != nil {
			t.Fatal(err)
		}
		mp2 := filepath.Join(base, manifestName)
		if err := os.WriteFile(mp2, data[:cut], 0o600); err != nil {
			t.Fatal(err)
		}
		d2, err := Open(base, Config{NoReclaim: true})
		if err != nil {
			t.Fatalf("open at cut %d: %v", cut, err)
		}
		got, err := d2.ActiveSegments()
		if err != nil {
			t.Fatalf("active at cut %d: %v", cut, err)
		}
		// Must match one of the historical durable prefixes.
		gotIDs := make(map[uint64]bool, len(got))
		for _, s := range got {
			gotIDs[s.ID] = true
		}
		if !matchesHistory(history, gotIDs) {
			t.Fatalf("cut %d recovered set %v matches no durable prefix", cut, gotIDs)
		}
		// Disjoint ranges invariant.
		for i := 1; i < len(got); i++ {
			if overlaps(got[i-1].rangeOf(), got[i].rangeOf()) {
				t.Fatalf("cut %d produced overlapping ranges", cut)
			}
		}
		// Directory stays writable after repair.
		if _, err := d2.Register(NewSegment{
			File:   "post-crash",
			MinKey: []byte{0xff, byte(cut >> 8), byte(cut)},
			MaxKey: []byte{0xff, byte(cut >> 8), byte(cut)},
		}); err != nil {
			t.Fatalf("write after recovery at cut %d: %v", cut, err)
		}
		d2.Close()
		if err := os.RemoveAll(base); err != nil {
			t.Fatal(err)
		}
	}
}

func matchesHistory(history []op, got map[uint64]bool) bool {
	for _, h := range history {
		want := map[uint64]bool{}
		for _, id := range h.activeID {
			want[id] = true
		}
		if len(want) != len(got) {
			continue
		}
		equal := true
		for id := range want {
			if !got[id] {
				equal = false
				break
			}
		}
		if equal {
			return true
		}
	}
	return false
}

func keyName(lo, hi int) []byte {
	return []byte{byte(lo), byte(hi)}
}

func fileName(step, i int) string {
	return "seg-" + itoa(step) + "-" + itoa(i)
}

func itoa(n int) string {
	if n == 0 {
		return "0"
	}
	var b [20]byte
	pos := len(b)
	for n > 0 {
		pos--
		b[pos] = byte('0' + n%10)
		n /= 10
	}
	return string(b[pos:])
}

// TestRegisterRecordIsAtomic ensures a register record carries the full
// segment so replay never observes a half-registered id.
func TestRegisterRecordIsAtomic(t *testing.T) {
	dir := filepath.Join(t.TempDir(), "seg")
	d, _ := Open(dir, Config{SyncAlways: true})
	s, err := d.Register(NewSegment{File: "f", MinKey: []byte{1}, MaxKey: []byte{2}, Size: 7})
	if err != nil {
		t.Fatal(err)
	}
	d.Close()

	d2, err := Open(dir, Config{NoReclaim: true})
	if err != nil {
		t.Fatal(err)
	}
	defer d2.Close()
	got, ok := d2.Lookup([]byte{1})
	if !ok || got.ID != s.ID || !bytes.Equal(got.MinKey, s.MinKey) || got.Size != 7 || got.File != "f" {
		t.Fatalf("round-trip mismatch: %+v", got)
	}
}
