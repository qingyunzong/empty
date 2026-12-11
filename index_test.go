package delayidx

import (
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"sync"
	"testing"
	"time"
)

const testBase = int64(1_700_000_000_000_000_000)

func fixedClock(base int64) func() time.Time {
	return func() time.Time { return time.Unix(0, base) }
}

func openTest(t *testing.T, dir string, opts ...Option) *Index {
	t.Helper()
	all := append([]Option{
		WithClock(fixedClock(testBase)),
		WithWALSize(1<<20, 8<<20),
	}, opts...)
	ix, err := Open(dir, all...)
	if err != nil {
		t.Fatalf("Open: %v", err)
	}
	return ix
}

func collectIDs(ds []Delivery) []string {
	ids := make([]string, len(ds))
	for i := range ds {
		ids[i] = ds[i].ID
	}
	sort.Strings(ids)
	return ids
}

func TestScheduleAdvanceAckAndReopen(t *testing.T) {
	dir := t.TempDir()
	ix := openTest(t, dir)

	const n = 500
	for i := 0; i < n; i++ {
		id := fmt.Sprintf("m-%04d", i)
		due := testBase + int64(i)*int64(time.Millisecond)
		if err := ix.ScheduleUnixNano(id, due, []byte(id)); err != nil {
			t.Fatalf("schedule %s: %v", id, err)
		}
	}
	if ix.Pending() != n {
		t.Fatalf("pending=%d want %d", ix.Pending(), n)
	}

	got, err := ix.AdvanceUnixNano(testBase + int64(100*time.Millisecond))
	if err != nil {
		t.Fatal(err)
	}
	if len(got) != 101 {
		t.Fatalf("first advance got %d want 101", len(got))
	}
	for i := 1; i < len(got); i++ {
		if got[i-1].DueUnixNano > got[i].DueUnixNano {
			t.Fatalf("deliveries not sorted at %d", i)
		}
	}
	acked := make([]string, 0, len(got))
	for i, d := range got {
		if i%2 == 0 {
			acked = append(acked, d.ID)
		}
	}
	if count, err := ix.Ack(acked...); err != nil || count != len(acked) {
		t.Fatalf("ack count=%d err=%v", count, err)
	}
	if ix.Pending() != n-len(acked) {
		t.Fatalf("pending after ack=%d want %d", ix.Pending(), n-len(acked))
	}

	if err := ix.Close(); err != nil {
		t.Fatal(err)
	}
	ix = openTest(t, dir)
	defer ix.Close()

	want := make(map[string]bool)
	for i := 0; i < n; i++ {
		id := fmt.Sprintf("m-%04d", i)
		if !contains(acked, id) {
			want[id] = true
		}
	}
	if ix.Pending() != len(want) {
		t.Fatalf("recovered pending=%d want %d", ix.Pending(), len(want))
	}
	all, err := ix.AdvanceUnixNano(testBase + int64(10*time.Second))
	if err != nil {
		t.Fatal(err)
	}
	if len(all) != len(want) {
		t.Fatalf("recovered advance got %d want %d", len(all), len(want))
	}
	for _, d := range all {
		if !want[d.ID] {
			t.Fatalf("unexpected or duplicate delivery %q", d.ID)
		}
		delete(want, d.ID)
	}
	if len(want) != 0 {
		t.Fatalf("missing %d deliveries", len(want))
	}
	if again, err := ix.AdvanceUnixNano(testBase + int64(20*time.Second)); err != nil || len(again) != 0 {
		t.Fatalf("second advance returned %d, err=%v", len(again), err)
	}
}

func contains(xs []string, s string) bool {
	for _, x := range xs {
		if x == s {
			return true
		}
	}
	return false
}

func TestCancelIsDurableAndNeverResurrects(t *testing.T) {
	dir := t.TempDir()
	ix := openTest(t, dir)
	for i := 0; i < 1000; i++ {
		id := fmt.Sprintf("c-%04d", i)
		if err := ix.ScheduleUnixNano(id, testBase+int64(time.Hour), nil); err != nil {
			t.Fatal(err)
		}
	}
	for i := 0; i < 1000; i += 2 {
		ok, err := ix.Cancel(fmt.Sprintf("c-%04d", i))
		if err != nil || !ok {
			t.Fatalf("cancel %d: ok=%v err=%v", i, ok, err)
		}
	}
	if ok, _ := ix.Cancel("c-0000"); ok {
		t.Fatal("second cancel succeeded")
	}
	if err := ix.Close(); err != nil {
		t.Fatal(err)
	}

	ix = openTest(t, dir)
	defer ix.Close()
	if ix.Pending() != 500 {
		t.Fatalf("pending=%d want 500", ix.Pending())
	}
	got, err := ix.AdvanceUnixNano(testBase + int64(2*time.Hour))
	if err != nil {
		t.Fatal(err)
	}
	if len(got) != 500 {
		t.Fatalf("got %d want 500", len(got))
	}
	for _, d := range got {
		var i int
		fmt.Sscanf(d.ID, "c-%04d", &i)
		if i%2 == 0 {
			t.Fatalf("cancelled message resurrected: %s", d.ID)
		}
	}
}

func TestDuplicateIDsAndReuse(t *testing.T) {
	ix := openTest(t, t.TempDir())
	defer ix.Close()
	if err := ix.ScheduleUnixNano("x", testBase+int64(time.Millisecond), nil); err != nil {
		t.Fatal(err)
	}
	if err := ix.ScheduleUnixNano("x", testBase+2*int64(time.Millisecond), nil); err != ErrDuplicate {
		t.Fatalf("duplicate err=%v", err)
	}
	if ok, _ := ix.Cancel("x"); !ok {
		t.Fatal("cancel failed")
	}
	if err := ix.ScheduleUnixNano("x", testBase+2*int64(time.Millisecond), []byte("new")); err != nil {
		t.Fatalf("reuse failed: %v", err)
	}
	got, _ := ix.AdvanceUnixNano(testBase + 3*int64(time.Millisecond))
	if len(got) != 1 || got[0].Payload[0] != 'n' {
		t.Fatalf("bad reuse delivery: %+v", got)
	}
	if n, err := ix.Ack("x"); n != 1 || err != nil {
		t.Fatalf("ack=%d err=%v", n, err)
	}
}

func TestDeadlineIsNeverEarly(t *testing.T) {
	dir := t.TempDir()
	ix := openTest(t, dir, WithTick(time.Millisecond))
	defer ix.Close()
	// Half a tick past an exact tick boundary. The wheel must round up.
	due := testBase + int64(500*time.Microsecond)
	if err := ix.ScheduleUnixNano("early", due, nil); err != nil {
		t.Fatal(err)
	}
	got, err := ix.AdvanceUnixNano(testBase + int64(499*time.Microsecond))
	if err != nil || len(got) != 0 {
		t.Fatalf("delivered early: %d %v", len(got), err)
	}
	got, err = ix.AdvanceUnixNano(testBase + int64(time.Millisecond))
	if err != nil || len(got) != 1 {
		t.Fatalf("not delivered on tick: %d %v", len(got), err)
	}
}

func TestAckDeliveriesChecksSequence(t *testing.T) {
	ix := openTest(t, t.TempDir())
	defer ix.Close()
	if err := ix.ScheduleUnixNano("a", testBase+int64(time.Millisecond), []byte("old")); err != nil {
		t.Fatal(err)
	}
	ds, err := ix.AdvanceUnixNano(testBase + 2*int64(time.Millisecond))
	if err != nil || len(ds) != 1 {
		t.Fatalf("advance=%d err=%v", len(ds), err)
	}
	stale := ds[0]
	if ok, _ := ix.Cancel("a"); ok {
		t.Fatal("delivered message should not be cancellable")
	}
	// Acking with a wrong sequence must not remove the message.
	stale.Sequence++
	if n, err := ix.AckDeliveries([]Delivery{stale}); n != 0 || err != nil {
		t.Fatalf("stale ack n=%d err=%v", n, err)
	}
	if ix.Pending() != 1 {
		t.Fatalf("stale ack removed message")
	}
	// The original delivery sequence works.
	orig := stale
	orig.Sequence--
	if n, err := ix.AckDeliveries([]Delivery{orig, orig}); n != 1 || err != nil {
		t.Fatalf("ack n=%d err=%v", n, err)
	}
	if ix.Pending() != 0 {
		t.Fatalf("pending=%d", ix.Pending())
	}
}

func TestCompactionPreservesState(t *testing.T) {
	dir := t.TempDir()
	ix := openTest(t, dir)
	for i := 0; i < 3000; i++ {
		if err := ix.ScheduleUnixNano(fmt.Sprintf("k-%05d", i), testBase+int64(time.Hour)+int64(i), nil); err != nil {
			t.Fatal(err)
		}
	}
	for i := 0; i < 3000; i += 3 {
		if _, err := ix.Cancel(fmt.Sprintf("k-%05d", i)); err != nil {
			t.Fatal(err)
		}
	}
	if err := ix.Compact(); err != nil {
		t.Fatal(err)
	}
	if err := ix.Close(); err != nil {
		t.Fatal(err)
	}
	ix = openTest(t, dir)
	defer ix.Close()
	if ix.Pending() != 2000 {
		t.Fatalf("pending after compact=%d want 2000", ix.Pending())
	}
}

func TestCorruptTailDoesNotBlockOpen(t *testing.T) {
	dir := t.TempDir()
	ix := openTest(t, dir)
	for i := 0; i < 200; i++ {
		if err := ix.ScheduleUnixNano(fmt.Sprintf("t-%03d", i), testBase+int64(time.Hour), nil); err != nil {
			t.Fatal(err)
		}
	}
	for i := 0; i < 50; i++ {
		if _, err := ix.Cancel(fmt.Sprintf("t-%03d", i)); err != nil {
			t.Fatal(err)
		}
	}
	walEnd := ix.Stats().WALBytes
	if err := ix.Close(); err != nil {
		t.Fatal(err)
	}
	wals, _ := filepath.Glob(filepath.Join(dir, "wal-*.pdx"))
	if len(wals) == 0 {
		t.Fatal("no WAL")
	}
	f, err := os.OpenFile(wals[0], os.O_RDWR, 0o600)
	if err != nil {
		t.Fatal(err)
	}
	garbage := make([]byte, 257)
	for i := range garbage {
		garbage[i] = 0xa5
	}
	if _, err := f.WriteAt(garbage, walEnd); err != nil {
		t.Fatal(err)
	}
	if err := f.Close(); err != nil {
		t.Fatal(err)
	}

	ix = openTest(t, dir)
	defer ix.Close()
	if ix.Pending() != 150 {
		t.Fatalf("pending after corrupt tail=%d want 150", ix.Pending())
	}
	if err := ix.ScheduleUnixNano("after-tail", testBase+2*int64(time.Hour), nil); err != nil {
		t.Fatalf("schedule after tail recovery: %v", err)
	}
	if err := ix.Close(); err != nil {
		t.Fatal(err)
	}
	ix = openTest(t, dir)
	defer ix.Close()
	if ix.Pending() != 151 {
		t.Fatalf("pending after second reopen=%d want 151", ix.Pending())
	}
}

func TestTornFinalRecordIsDiscarded(t *testing.T) {
	dir := t.TempDir()
	ix := openTest(t, dir)
	for i := 0; i < 20; i++ {
		if err := ix.ScheduleUnixNano(fmt.Sprintf("r-%02d", i), testBase+int64(time.Hour), nil); err != nil {
			t.Fatal(err)
		}
	}
	walEnd := ix.Stats().WALBytes
	if err := ix.Close(); err != nil {
		t.Fatal(err)
	}
	wals, _ := filepath.Glob(filepath.Join(dir, "wal-*.pdx"))
	if len(wals) != 1 {
		t.Fatalf("got %d WAL files", len(wals))
	}
	if err := os.Truncate(wals[0], walEnd-5); err != nil {
		t.Fatal(err)
	}
	ix = openTest(t, dir)
	defer ix.Close()
	if ix.Pending() != 19 {
		t.Fatalf("pending after torn record=%d want 19", ix.Pending())
	}
	if err := ix.ScheduleUnixNano("r-new", testBase+2*int64(time.Hour), nil); err != nil {
		t.Fatalf("append after torn tail: %v", err)
	}
}

func TestConcurrentAccess(t *testing.T) {
	dir := t.TempDir()
	ix := openTest(t, dir)
	defer ix.Close()

	const workers = 8
	const perWorker = 1000
	var wg sync.WaitGroup
	errs := make(chan error, workers+1)
	for w := 0; w < workers; w++ {
		wg.Add(1)
		go func(w int) {
			defer wg.Done()
			for i := 0; i < perWorker; i++ {
				id := fmt.Sprintf("w%d-%04d", w, i)
				if err := ix.ScheduleUnixNano(id, testBase+int64(time.Hour)+int64(i), []byte(id)); err != nil {
					errs <- err
					return
				}
				if i%3 == 0 {
					if _, err := ix.Cancel(id); err != nil {
						errs <- err
						return
					}
				}
			}
		}(w)
	}
	done := make(chan struct{})
	go func() {
		defer close(done)
		for i := 0; i < 300; i++ {
			ds, err := ix.AdvanceUnixNano(testBase + int64(i)*int64(time.Millisecond))
			if err != nil {
				errs <- err
				return
			}
			ids := make([]string, len(ds))
			for j := range ds {
				ids[j] = ds[j].ID
			}
			if len(ids) > 0 {
				if _, err := ix.Ack(ids...); err != nil {
					errs <- err
					return
				}
			}
			_ = ix.Stats()
		}
	}()
	wg.Wait()
	<-done
	close(errs)
	for err := range errs {
		t.Fatal(err)
	}
	// Advance everything that remains and make sure no id is delivered twice.
	ds, err := ix.AdvanceUnixNano(testBase + 2*int64(time.Hour))
	if err != nil {
		t.Fatal(err)
	}
	seen := make(map[string]bool, len(ds))
	for _, d := range ds {
		if seen[d.ID] {
			t.Fatalf("duplicate delivery %q", d.ID)
		}
		seen[d.ID] = true
	}
}
