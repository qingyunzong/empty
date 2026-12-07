package keyshared

import (
	"fmt"
	"testing"
)

// keyOwnedBy returns a key whose hash routes to want on the given router.
func keyOwnedBy(t *testing.T, r *StickyHashRangeRouter, want, prefix string) string {
	t.Helper()
	for i := 0; ; i++ {
		k := fmt.Sprintf("%s-%d", prefix, i)
		if c, _ := r.Select(KeyHashOf(k)); c == want {
			return k
		}
		if i > 1_000_000 {
			t.Fatalf("no key found for consumer %q", want)
		}
	}
}

func TestRouterRangesCoverSpaceExactly(t *testing.T) {
	for _, n := range []int{1, 2, 3, 7} {
		r := NewStickyHashRangeRouter(100)
		for i := 0; i < n; i++ {
			r.AddConsumer(fmt.Sprintf("c%d", i))
		}
		var total uint64
		for id, rs := range r.Ranges() {
			for _, rg := range rs {
				if rg.Start > rg.End {
					t.Fatalf("n=%d consumer %s: inverted range %v", n, id, rg)
				}
				total += rg.Len()
				for h := rg.Start; ; h++ {
					if c, _ := r.Select(h); c != id {
						t.Fatalf("n=%d: hash %d in range %v of %s but Select gives %s", n, h, rg, id, c)
					}
					if h == rg.End {
						break
					}
				}
			}
		}
		if total != uint64(HashSpaceSize) {
			t.Fatalf("n=%d: ranges cover %d slots, want %d", n, total, HashSpaceSize)
		}
	}
}

func TestRouterMinimalMigration(t *testing.T) {
	r := NewStickyHashRangeRouter(100)
	for _, id := range []string{"a", "b", "c"} {
		r.AddConsumer(id)
	}
	before := make(map[uint32]string, HashSpaceSize)
	for h := uint32(0); h < HashSpaceSize; h++ {
		c, _ := r.Select(h)
		before[h] = c
	}
	r.AddConsumer("d")
	moved := 0
	for h := uint32(0); h < HashSpaceSize; h++ {
		c, _ := r.Select(h)
		if before[h] != c {
			moved++
			if c != "d" {
				t.Fatalf("hash %d migrated between existing consumers %s -> %s", h, before[h], c)
			}
		}
	}
	frac := float64(moved) / float64(HashSpaceSize)
	if frac < 0.05 || frac > 0.45 {
		t.Fatalf("migration fraction %.3f outside [0.05, 0.45]", frac)
	}

	r.RemoveConsumer("d")
	for h := uint32(0); h < HashSpaceSize; h++ {
		if c, _ := r.Select(h); c != before[h] {
			t.Fatalf("after removing d, hash %d owned by %s, want original %s", h, c, before[h])
		}
	}
}

func TestOutOfOrderAckMergeAndMarkDelete(t *testing.T) {
	var delivered []Message
	d := NewDispatcher(100, func(_ string, m Message) { delivered = append(delivered, m) })
	d.AddConsumer("solo")
	for id := int64(1); id <= 10; id++ {
		d.Dispatch(Message{EntryID: id, Key: fmt.Sprintf("k%d", id)})
	}
	if len(delivered) != 10 {
		t.Fatalf("delivered %d messages, want 10", len(delivered))
	}

	// Out-of-order individual acks leave holes: {3, 6, 8, 9, 10} unacked.
	for _, id := range []int64{1, 2, 4, 5, 7} {
		if err := d.Ack("solo", id); err != nil {
			t.Fatal(err)
		}
	}
	if got := d.MarkDeletePosition(); got != 2 {
		t.Fatalf("markDelete = %d, want 2", got)
	}
	want := []Interval{{4, 5}, {7, 7}}
	got := d.Tracker().AckedIntervals()
	if fmt.Sprint(got) != fmt.Sprint(want) {
		t.Fatalf("acked intervals = %v, want %v", got, want)
	}

	// Filling the lowest hole merges intervals and advances the cursor.
	if err := d.Ack("solo", 3); err != nil {
		t.Fatal(err)
	}
	if got := d.MarkDeletePosition(); got != 5 {
		t.Fatalf("markDelete = %d, want 5", got)
	}
	if err := d.Ack("solo", 6); err != nil {
		t.Fatal(err)
	}
	if got := d.MarkDeletePosition(); got != 7 {
		t.Fatalf("markDelete = %d, want 7", got)
	}
	for _, id := range []int64{8, 9, 10} {
		if err := d.Ack("solo", id); err != nil {
			t.Fatal(err)
		}
	}
	if got := d.MarkDeletePosition(); got != 10 {
		t.Fatalf("markDelete = %d, want 10", got)
	}
	if n := len(d.Tracker().AckedIntervals()); n != 0 {
		t.Fatalf("residual ack intervals: %d", n)
	}

	// Double ack and foreign-consumer ack are rejected.
	if err := d.Ack("solo", 10); err == nil {
		t.Fatal("expected error for double ack")
	}
	d.Dispatch(Message{EntryID: 11, Key: "k11"})
	if err := d.Ack("ghost", 11); err == nil {
		t.Fatal("expected error for foreign consumer ack")
	}
}

type delivery struct {
	consumer string
	entryID  int64
	key      string
}

func TestScaleUpSameKeyOrderingBarrier(t *testing.T) {
	// Pre-compute a key that will belong to "B" once B joins.
	probe := NewStickyHashRangeRouter(100)
	probe.AddConsumer("A")
	probe.AddConsumer("B")
	key := keyOwnedBy(t, probe, "B", "hot")

	var log []delivery
	d := NewDispatcher(100, func(c string, m Message) {
		log = append(log, delivery{c, m.EntryID, m.Key})
	})
	d.AddConsumer("A")
	for id := int64(1); id <= 5; id++ {
		d.Dispatch(Message{EntryID: id, Key: key})
	}
	for _, dl := range log {
		if dl.consumer != "A" {
			t.Fatalf("entry %d went to %s before B joined", dl.entryID, dl.consumer)
		}
	}

	// B joins; the key migrates to B's range, but A still holds 1..5.
	d.AddConsumer("B")
	for id := int64(6); id <= 10; id++ {
		if c, ok := d.Dispatch(Message{EntryID: id, Key: key}); ok || c != "" {
			t.Fatalf("entry %d dispatched despite foreign in-flight predecessor", id)
		}
	}
	if got := d.BlockedCount(); got != 5 {
		t.Fatalf("blocked = %d, want 5", got)
	}
	if len(log) != 5 {
		t.Fatalf("delivered %d messages while predecessors in flight, want 5", len(log))
	}

	// Acks from the old owner release the barrier in order.
	for id := int64(1); id <= 4; id++ {
		if err := d.Ack("A", id); err != nil {
			t.Fatal(err)
		}
		if got := d.BlockedCount(); got != 5 {
			t.Fatalf("blocked = %d after acking %d, want 5 (entry 5 still in flight)", got, id)
		}
	}
	if err := d.Ack("A", 5); err != nil {
		t.Fatal(err)
	}
	if got := d.BlockedCount(); got != 0 {
		t.Fatalf("blocked = %d, want 0", got)
	}
	if len(log) != 10 {
		t.Fatalf("delivered %d messages, want 10", len(log))
	}
	for i, dl := range log {
		wantEntry := int64(i + 1)
		if dl.entryID != wantEntry {
			t.Fatalf("delivery %d is entry %d, want %d (per-key order broken)", i, dl.entryID, wantEntry)
		}
		wantConsumer := "A"
		if dl.entryID > 5 {
			wantConsumer = "B"
		}
		if dl.consumer != wantConsumer {
			t.Fatalf("entry %d delivered to %s, want %s", dl.entryID, dl.consumer, wantConsumer)
		}
	}
	if d.Barrier().RecentlyJoined("B") {
		t.Fatal("B should have left the recently-joined set after pre-join backlog drained")
	}
}

func TestDisconnectPartialRedelivery(t *testing.T) {
	probe := NewStickyHashRangeRouter(100)
	for _, id := range []string{"A", "B", "C"} {
		probe.AddConsumer(id)
	}
	keyB := keyOwnedBy(t, probe, "B", "kb")
	keyA := keyOwnedBy(t, probe, "A", "ka")

	var log []delivery
	d := NewDispatcher(100, func(c string, m Message) {
		log = append(log, delivery{c, m.EntryID, m.Key})
	})
	for _, id := range []string{"A", "B", "C"} {
		d.AddConsumer(id)
	}
	// Entries 1,2,4 -> B's key; entry 3 -> A's key.
	d.Dispatch(Message{EntryID: 1, Key: keyB})
	d.Dispatch(Message{EntryID: 2, Key: keyB})
	d.Dispatch(Message{EntryID: 3, Key: keyA})
	d.Dispatch(Message{EntryID: 4, Key: keyB})

	// B acks entry 2 out of order, leaving holes 1 and 4 in flight.
	if err := d.Ack("B", 2); err != nil {
		t.Fatal(err)
	}

	// B disconnects: only its unacked holes are redelivered, in order,
	// each to the key's new owner among {A, C}.
	before := len(log)
	d.RemoveConsumer("B")
	redelivered := log[before:]
	if len(redelivered) != 2 || redelivered[0].entryID != 1 || redelivered[1].entryID != 4 {
		t.Fatalf("redelivered = %v, want entries [1 4] in order", redelivered)
	}
	newOwner, _ := d.Router().Select(KeyHashOf(keyB))
	if newOwner == "B" {
		t.Fatal("B still owns the key after removal")
	}
	for _, dl := range redelivered {
		if dl.consumer != newOwner {
			t.Fatalf("entry %d redelivered to %s, want new owner %s", dl.entryID, dl.consumer, newOwner)
		}
	}
	// Entry 2 stays acked; the cursor state is untouched by the disconnect.
	if got := d.MarkDeletePosition(); got != 0 {
		t.Fatalf("markDelete = %d, want 0 (entry 1 still unacked)", got)
	}
	if got := d.Tracker().AckedIntervals(); fmt.Sprint(got) != "[[2, 2]]" {
		t.Fatalf("acked intervals = %v, want [[2, 2]]", got)
	}
	if got := d.Tracker().InFlightOf("B"); len(got) != 0 {
		t.Fatalf("B still has in-flight entries %v", got)
	}
	// A's own message was never disturbed, and the redelivered holes are
	// now tracked as in-flight at the new owner.
	if got := d.Tracker().InFlightOf("A"); !containsID(got, 3) {
		t.Fatalf("A in-flight = %v, want entry 3 still present", got)
	}
	if got := d.Tracker().InFlightOf(newOwner); !containsID(got, 1) || !containsID(got, 4) {
		t.Fatalf("new owner %s in-flight = %v, want entries 1 and 4", newOwner, got)
	}
}

func containsID(ids []int64, want int64) bool {
	for _, id := range ids {
		if id == want {
			return true
		}
	}
	return false
}

func TestBarrierReleaseViaRedelivery(t *testing.T) {
	probe := NewStickyHashRangeRouter(100)
	probe.AddConsumer("A")
	probe.AddConsumer("B")
	key := keyOwnedBy(t, probe, "B", "mv")

	var log []delivery
	d := NewDispatcher(100, func(c string, m Message) {
		log = append(log, delivery{c, m.EntryID, m.Key})
	})
	d.AddConsumer("A")
	for id := int64(1); id <= 3; id++ {
		d.Dispatch(Message{EntryID: id, Key: key})
	}
	d.AddConsumer("B")
	// Blocked behind A's unacked 1..3.
	d.Dispatch(Message{EntryID: 4, Key: key})
	d.Dispatch(Message{EntryID: 5, Key: key})
	if got := d.BlockedCount(); got != 2 {
		t.Fatalf("blocked = %d, want 2", got)
	}

	// A disconnects without acking: 1..3 are redelivered to B (the only
	// remaining consumer), which releases the barrier for 4 and 5.
	before := len(log)
	d.RemoveConsumer("A")
	if got := d.BlockedCount(); got != 0 {
		t.Fatalf("blocked = %d after redelivery, want 0", got)
	}
	after := log[before:]
	if len(after) != 5 {
		t.Fatalf("delivered %d messages after reconnect, want 5", len(after))
	}
	for i, dl := range after {
		if dl.entryID != int64(i+1) {
			t.Fatalf("post-reconnect delivery %d is entry %d, want %d", i, dl.entryID, i+1)
		}
		if dl.consumer != "B" {
			t.Fatalf("entry %d redelivered to %s, want B", dl.entryID, dl.consumer)
		}
	}
	// All five entries are now in flight at B; acking them advances the cursor.
	for id := int64(1); id <= 5; id++ {
		if err := d.Ack("B", id); err != nil {
			t.Fatal(err)
		}
	}
	if got := d.MarkDeletePosition(); got != 5 {
		t.Fatalf("markDelete = %d, want 5", got)
	}
}
