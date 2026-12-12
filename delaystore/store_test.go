package delaystore

import (
	"fmt"
	"sync"
	"testing"
	"time"
)

func open(t *testing.T, dir string, opts *Options) *Store {
	t.Helper()
	s, err := Open(dir, opts)
	if err != nil {
		t.Fatalf("Open: %v", err)
	}
	t.Cleanup(func() { s.Close() })
	return s
}

func collect() (*[]string, DeliverFunc) {
	got := &[]string{}
	return got, func(t Task) { *got = append(*got, t.ID) }
}

func TestDeliverAtDue(t *testing.T) {
	s := open(t, t.TempDir(), nil)
	base := time.Now()
	s.Add(Task{ID: "a", Due: base.Add(time.Minute)})
	s.Add(Task{ID: "b", Due: base.Add(time.Hour)})
	got, fn := collect()
	n, err := s.Advance(base.Add(30*time.Second), fn)
	if err != nil || n != 0 || len(*got) != 0 {
		t.Fatalf("early delivery: n=%d got=%v err=%v", n, *got, err)
	}
	n, _ = s.Advance(base.Add(2*time.Minute), fn)
	if n != 1 || len(*got) != 1 || (*got)[0] != "a" {
		t.Fatalf("want only a, n=%d got=%v", n, *got)
	}
	n, _ = s.Advance(base.Add(3*time.Minute), fn)
	if n != 0 || len(*got) != 1 {
		t.Fatalf("redelivery: n=%d got=%v", n, *got)
	}
	if st := s.Stats(); st.Active != 1 || st.Delivered != 1 {
		t.Fatalf("stats: %+v", st)
	}
}

func TestCancelPreventsDelivery(t *testing.T) {
	s := open(t, t.TempDir(), nil)
	now := time.Now()
	s.Add(Task{ID: "x", Due: now.Add(time.Second)})
	ok, err := s.Cancel("x")
	if !ok || err != nil {
		t.Fatalf("cancel: ok=%v err=%v", ok, err)
	}
	if ok, _ := s.Cancel("x"); ok {
		t.Fatal("second cancel should report false")
	}
	if ok, _ := s.Cancel("missing"); ok {
		t.Fatal("cancel of unknown id should report false")
	}
	got, fn := collect()
	if n, _ := s.Advance(now.Add(time.Minute), fn); n != 0 || len(*got) != 0 {
		t.Fatalf("cancelled task delivered: n=%d got=%v", n, *got)
	}
}

func TestDuplicateIDRejected(t *testing.T) {
	s := open(t, t.TempDir(), nil)
	t1 := Task{ID: "dup", Due: time.Now().Add(time.Minute)}
	if err := s.Add(t1); err != nil {
		t.Fatal(err)
	}
	if err := s.Add(t1); err != ErrDuplicateID {
		t.Fatalf("want ErrDuplicateID, got %v", err)
	}
	if err := s.Add(Task{Due: time.Now()}); err != ErrEmptyID {
		t.Fatalf("want ErrEmptyID, got %v", err)
	}
}

func TestRestartNoRedelivery(t *testing.T) {
	dir := t.TempDir()
	base := time.Now()
	s1 := open(t, dir, nil)
	s1.Add(Task{ID: "done", Due: base.Add(time.Minute), Payload: []byte("p1")})
	s1.Add(Task{ID: "pending", Due: base.Add(time.Hour), Payload: []byte("p2")})
	_, fn := collect()
	if n, _ := s1.Advance(base.Add(2*time.Minute), fn); n != 1 {
		t.Fatalf("n=%d", n)
	}
	s1.Close()
	s2 := open(t, dir, nil)
	got2, fn2 := collect()
	n, err := s2.Advance(base.Add(2*time.Hour), fn2)
	if err != nil {
		t.Fatal(err)
	}
	if n != 1 || len(*got2) != 1 || (*got2)[0] != "pending" {
		t.Fatalf("delivered task re-fired after restart: n=%d got=%v", n, *got2)
	}
	if st := s2.Stats(); st.Active != 0 {
		t.Fatalf("stats: %+v", st)
	}
}

func TestRestartBackfillsExpiredTasks(t *testing.T) {
	dir := t.TempDir()
	base := time.Now()
	s1 := open(t, dir, nil)
	for i := 0; i < 100; i++ {
		s1.Add(Task{ID: fmt.Sprintf("t%d", i), Due: base.Add(time.Duration(i) * time.Minute)})
	}
	s1.Close()
	s2 := open(t, dir, nil)
	got, fn := collect()
	n, err := s2.Advance(base.Add(200*time.Minute), fn)
	if err != nil {
		t.Fatal(err)
	}
	if n != 100 || len(*got) != 100 {
		t.Fatalf("backfill missed tasks: n=%d got=%d", n, len(*got))
	}
}

func TestCancelSurvivesRestart(t *testing.T) {
	dir := t.TempDir()
	now := time.Now()
	s1 := open(t, dir, nil)
	s1.Add(Task{ID: "c", Due: now.Add(time.Minute)})
	s1.Cancel("c")
	s1.Close()
	s2 := open(t, dir, nil)
	got, fn := collect()
	if n, _ := s2.Advance(now.Add(time.Hour), fn); n != 0 || len(*got) != 0 {
		t.Fatalf("cancelled task delivered after restart: n=%d got=%v", n, *got)
	}
}

func TestClockRollback(t *testing.T) {
	s := open(t, t.TempDir(), nil)
	base := time.Now()
	s.Add(Task{ID: "r", Due: base.Add(10 * time.Minute)})
	got, fn := collect()
	s.Advance(base.Add(20*time.Minute), fn)
	n, _ := s.Advance(base.Add(5*time.Minute), fn)
	if n != 0 || len(*got) != 1 {
		t.Fatalf("rollback changed delivery: n=%d got=%v", n, *got)
	}
	if st := s.Stats(); st.ClockRollbacks != 1 {
		t.Fatalf("rollback not detected: %+v", st)
	}
	n, _ = s.Advance(base.Add(30*time.Minute), fn)
	if n != 0 || len(*got) != 1 {
		t.Fatalf("duplicate after rollback: n=%d got=%v", n, *got)
	}
}

func TestNextDue(t *testing.T) {
	s := open(t, t.TempDir(), nil)
	if _, ok := s.NextDue(); ok {
		t.Fatal("empty store reports a due time")
	}
	due := time.Now().Add(time.Minute).Truncate(time.Microsecond)
	s.Add(Task{ID: "n", Due: due})
	got, ok := s.NextDue()
	if !ok || !got.Equal(due) {
		t.Fatalf("NextDue=%v ok=%v, want %v", got, ok, due)
	}
}

func TestCompactionKeepsState(t *testing.T) {
	dir := t.TempDir()
	opts := &Options{SnapshotThreshold: 50}
	now := time.Now()
	s1 := open(t, dir, opts)
	for i := 0; i < 200; i++ {
		s1.Add(Task{ID: fmt.Sprintf("k%d", i), Due: now.Add(time.Hour)})
	}
	for i := 0; i < 100; i++ {
		s1.Cancel(fmt.Sprintf("k%d", i))
	}
	if st := s1.Stats(); st.Active != 100 {
		t.Fatalf("active=%d", st.Active)
	}
	s1.Close()
	s2 := open(t, dir, opts)
	if st := s2.Stats(); st.Active != 100 {
		t.Fatalf("after recovery active=%d", st.Active)
	}
	got, fn := collect()
	n, _ := s2.Advance(now.Add(2*time.Hour), fn)
	if n != 100 || len(*got) != 100 {
		t.Fatalf("n=%d got=%d", n, len(*got))
	}
	for _, id := range *got {
		var num int
		fmt.Sscanf(id, "k%d", &num)
		if num < 100 {
			t.Fatalf("cancelled task %s delivered after compaction+restart", id)
		}
	}
}

func TestConcurrentAddCancelAdvance(t *testing.T) {
	s := open(t, t.TempDir(), nil)
	base := time.Now()
	var wg sync.WaitGroup
	for w := 0; w < 8; w++ {
		wg.Add(1)
		go func(w int) {
			defer wg.Done()
			for i := 0; i < 2000; i++ {
				id := fmt.Sprintf("w%d-%d", w, i)
				if err := s.Add(Task{ID: id, Due: base.Add(time.Minute)}); err != nil {
					t.Error(err)
					return
				}
				if i%2 == 0 {
					s.Cancel(id)
				}
			}
		}(w)
	}
	stop := make(chan struct{})
	var spinWG sync.WaitGroup
	spinWG.Add(1)
	go func() {
		defer spinWG.Done()
		_, fn := collect()
		for {
			select {
			case <-stop:
				return
			default:
				s.Advance(time.Now(), fn)
			}
		}
	}()
	wg.Wait()
	close(stop)
	spinWG.Wait()
	got, fn := collect()
	s.Advance(base.Add(time.Hour), fn)
	seen := make(map[string]int, len(*got))
	for _, id := range *got {
		seen[id]++
	}
	for id, c := range seen {
		if c != 1 {
			t.Fatalf("task %s delivered %d times", id, c)
		}
	}
	if st := s.Stats(); st.Active != 0 {
		t.Fatalf("active=%d after full advance", st.Active)
	}
}

func TestPayloadRoundTrip(t *testing.T) {
	dir := t.TempDir()
	now := time.Now()
	s1 := open(t, dir, nil)
	s1.Add(Task{ID: "p", Due: now.Add(time.Minute), Payload: []byte("hello-payload")})
	s1.Close()
	s2 := open(t, dir, nil)
	var got Task
	s2.Advance(now.Add(time.Hour), func(tk Task) { got = tk })
	if string(got.Payload) != "hello-payload" {
		t.Fatalf("payload=%q", got.Payload)
	}
}
