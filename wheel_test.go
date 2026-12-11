package delayidx

import (
	"fmt"
	"math/rand"
	"sort"
	"testing"
)

func TestWheelMatchesReference(t *testing.T) {
	rng := rand.New(rand.NewSource(7))
	w := newWheel(1_000_000)
	alive := make(map[string]*entry)
	now := int64(1_000_000)

	for i := 0; i < 20000; i++ {
		id := string(rune('a' + i%26))
		id += string(rune('0' + (i/26)%10))
		id += string(rune('A' + (i/260)%26))
		id += string(rune('0' + (i/6760)%10))
		switch rng.Intn(4) {
		case 0, 1:
			if old := alive[id]; old != nil {
				w.remove(old)
			}
			delta := int64(rng.Intn(40_000_000) - 500_000)
			e := &entry{id: id, due: now + delta, rev: uint64(i + 1), level: -1, slot: -1}
			alive[id] = e
			w.insert(e)
		case 2:
			if e := alive[id]; e != nil {
				w.remove(e)
				delete(alive, id)
			}
		case 3:
			step := int64(rng.Intn(2_000_000))
			now += step
			var got []*entry
			w.advance(now, 1<<12, &got)
			gotIDs := make(map[string]bool, len(got))
			for _, e := range got {
				gotIDs[e.id] = true
				if e.due > now {
					t.Fatalf("wheel returned future entry: due=%d now=%d", e.due, now)
				}
			}
			var want []string
			for _, e := range alive {
				if e.due <= now {
					want = append(want, e.id)
				}
			}
			sort.Strings(want)
			if len(want) != len(got) {
				var gd []string
				for _, e := range got {
					gd = append(gd, fmt.Sprintf("%s/%d", e.id, e.due))
				}
				t.Fatalf("step %d now=%d: got %d due entries %v, want %d %v", i, now, len(got), gd, len(want), want)
			}
			for _, id := range want {
				if !gotIDs[id] {
					t.Fatalf("step %d: missed due entry %q", i, id)
				}
			}
			for _, e := range got {
				delete(alive, e.id)
			}
			var future []*entry
			for _, e := range alive {
				if e.due <= now {
					future = append(future, e)
				}
			}
			if len(future) != 0 {
				t.Fatalf("step %d: due entries left in wheel", i)
			}
			if w.length != len(alive) {
				t.Fatalf("wheel length=%d map length=%d", w.length, len(alive))
			}
		}
		validateWheel(t, i, w, alive)
	}

	var got []*entry
	w.advance(now+2_000_000_000, 1<<12, &got)
	if len(got) != len(alive) {
		t.Fatalf("final sweep got %d, want %d", len(got), len(alive))
	}
	if w.length != 0 {
		t.Fatalf("wheel not empty: %d", w.length)
	}
}

func validateWheel(t *testing.T, step int, w *wheel, alive map[string]*entry) {
	t.Helper()
	seen := make(map[*entry]bool)
	for level := 0; level < wheelLevels; level++ {
		for idx := 0; idx < wheelSize; idx++ {
			for e := w.slots[level][idx].head; e != nil; e = e.next {
				if seen[e] {
					t.Fatalf("step %d: entry %s linked twice", step, e.id)
				}
				seen[e] = true
				cur := alive[e.id]
				if cur != e {
					t.Fatalf("step %d: stale entry %s due=%d level=%d slot=%d cur=%v", step, e.id, e.due, e.level, e.slot, cur != nil)
				}
			}
		}
	}
	for id, e := range alive {
		if !seen[e] {
			t.Fatalf("step %d: live entry %s due=%d not in wheel", step, id, e.due)
		}
	}
	if len(seen) != w.length {
		t.Fatalf("step %d: length=%d seen=%d", step, w.length, len(seen))
	}
}

func TestWheelExactBoundaries(t *testing.T) {
	base := int64(0x1_0000_0000)
	for _, delta := range []int64{0, 1, 255, 256, 257, 65535, 65536, 65537, 1 << 24, 1 << 32} {
		w := newWheel(base)
		e := &entry{id: "x", due: base + delta, rev: 1, level: -1, slot: -1}
		w.insert(e)
		var got []*entry
		if delta > 0 {
			w.advance(base+delta-1, 1<<10, &got)
			if len(got) != 0 {
				t.Fatalf("delta %d delivered early", delta)
			}
		}
		w.advance(base+delta, 1<<10, &got)
		if len(got) != 1 || got[0] != e {
			t.Fatalf("delta %d not delivered at boundary (got %d)", delta, len(got))
		}
	}
}

func TestWheelOverdueInsertion(t *testing.T) {
	w := newWheel(5000)
	e := &entry{id: "late", due: 4000, rev: 1, level: -1, slot: -1}
	w.insert(e)
	var got []*entry
	// Advancing without changing the clock must still release the overdue
	// entry from the current slot.
	w.advance(5000, 16, &got)
	if len(got) != 1 || got[0] != e {
		t.Fatalf("overdue entry not released: %d", len(got))
	}
}
