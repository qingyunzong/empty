package zktree

import (
	"sync"
	"testing"
)

func newTestTracker(t *testing.T) *SessionTracker {
	t.Helper()
	tracker, err := NewSessionTracker(1000, 2000, 20000)
	if err != nil {
		t.Fatalf("NewSessionTracker: %v", err)
	}
	return tracker
}

func TestNewSessionTrackerValidation(t *testing.T) {
	if _, err := NewSessionTracker(0, 2000, 20000); err == nil {
		t.Fatal("expected error for non-positive tickTime")
	}
	if _, err := NewSessionTracker(1000, 500, 20000); err == nil {
		t.Fatal("expected error when minTimeout < tickTime")
	}
	if _, err := NewSessionTracker(1000, 20000, 2000); err == nil {
		t.Fatal("expected error when maxTimeout < minTimeout")
	}
}

func TestNegotiateTimeout(t *testing.T) {
	tracker := newTestTracker(t)
	cases := []struct {
		requested int64
		want      int64
	}{
		{-1, 2000},
		{0, 2000},
		{1500, 2000},
		{4000, 4000},
		{99999, 20000},
	}
	for _, tc := range cases {
		if got := tracker.NegotiateTimeout(tc.requested); got != tc.want {
			t.Fatalf("NegotiateTimeout(%d) = %d, want %d", tc.requested, got, tc.want)
		}
	}
}

func TestBucketAlignment(t *testing.T) {
	tracker := newTestTracker(t)
	// now=500, timeout negotiated to 2000 -> expiry=2500 -> next tick boundary 3000.
	timeout, deadline, err := tracker.CreateSession(1, 100, 500)
	if err != nil {
		t.Fatalf("CreateSession: %v", err)
	}
	if timeout != 2000 || deadline != 3000 {
		t.Fatalf("timeout=%d deadline=%d, want 2000/3000", timeout, deadline)
	}

	// Exact boundary still advances one full tick (ZooKeeper ExpiryQueue rule).
	timeout, deadline, err = tracker.CreateSession(2, 2000, 1000)
	if err != nil {
		t.Fatalf("CreateSession: %v", err)
	}
	if timeout != 2000 || deadline != 4000 {
		t.Fatalf("timeout=%d deadline=%d, want 2000/4000", timeout, deadline)
	}

	if _, _, err := tracker.CreateSession(1, 2000, 500); err != ErrSessionExists {
		t.Fatalf("duplicate session err = %v, want ErrSessionExists", err)
	}
}

func TestTouchSessionMovesBucket(t *testing.T) {
	tracker := newTestTracker(t)
	_, deadline, err := tracker.CreateSession(7, 4000, 0)
	if err != nil {
		t.Fatalf("CreateSession: %v", err)
	}
	if deadline != 5000 {
		t.Fatalf("initial deadline = %d, want 5000", deadline)
	}

	// Renewal at 2500: expiry 6500 -> bucket 7000.
	next, err := tracker.TouchSession(7, 2500)
	if err != nil {
		t.Fatalf("TouchSession: %v", err)
	}
	if next != 7000 {
		t.Fatalf("renewed deadline = %d, want 7000", next)
	}

	// The old bucket must no longer contain the session.
	tracker.mu.Lock()
	oldBucket := tracker.buckets[5000]
	tracker.mu.Unlock()
	if len(oldBucket) != 0 {
		t.Fatalf("old bucket still holds %d sessions", len(oldBucket))
	}

	if got, _ := tracker.Deadline(7); got != 7000 {
		t.Fatalf("Deadline = %d, want 7000", got)
	}
	if _, err := tracker.TouchSession(404, 2500); err != ErrNoSession {
		t.Fatalf("touch unknown session err = %v, want ErrNoSession", err)
	}

	// Touching within the same bucket keeps the same deadline.
	same, err := tracker.TouchSession(7, 2600)
	if err != nil || same != 7000 {
		t.Fatalf("same-bucket touch = %d, %v; want 7000, nil", same, err)
	}
}

func TestExpireBuckets(t *testing.T) {
	tracker := newTestTracker(t)
	for _, id := range []int64{10, 20, 30} {
		if _, _, err := tracker.CreateSession(id, 2000, 0); err != nil {
			t.Fatalf("CreateSession(%d): %v", id, err)
		}
	}
	// All land in bucket 3000; none expire at 2999.
	if got := tracker.Expire(2999); len(got) != 0 {
		t.Fatalf("Expire(2999) = %v, want none", got)
	}
	expired := tracker.Expire(3000)
	if len(expired) != 3 || expired[0] != 10 || expired[2] != 30 {
		t.Fatalf("Expire(3000) = %v, want sorted [10 20 30]", expired)
	}
	if tracker.SessionCount() != 0 {
		t.Fatalf("SessionCount = %d, want 0", tracker.SessionCount())
	}
}

func TestPartialExpireKeepsRenewedSessions(t *testing.T) {
	tracker := newTestTracker(t)
	_, _, _ = tracker.CreateSession(1, 2000, 0)              // bucket 3000
	_, _, _ = tracker.CreateSession(2, 2000, 0)              // bucket 3000
	if _, err := tracker.TouchSession(2, 2500); err != nil { // bucket 5000
		t.Fatalf("TouchSession: %v", err)
	}
	expired := tracker.Expire(3000)
	if len(expired) != 1 || expired[0] != 1 {
		t.Fatalf("Expire = %v, want only session 1", expired)
	}
	if !tracker.CheckSession(2) {
		t.Fatal("renewed session 2 must survive")
	}
}

func TestRemoveAndReconnect(t *testing.T) {
	tracker := newTestTracker(t)
	_, _, _ = tracker.CreateSession(99, 2000, 0)
	if err := tracker.RemoveSession(99); err != nil {
		t.Fatalf("RemoveSession: %v", err)
	}
	if tracker.CheckSession(99) {
		t.Fatal("session must be gone after remove")
	}
	if err := tracker.RemoveSession(99); err != ErrNoSession {
		t.Fatalf("double remove err = %v, want ErrNoSession", err)
	}

	_, _, _ = tracker.CreateSession(100, 2000, 0)
	deadline, err := tracker.Reconnect(100, 2000)
	if err != nil || deadline != 5000 {
		t.Fatalf("Reconnect = %d, %v; want 5000, nil", deadline, err)
	}
	if _, err := tracker.Reconnect(101, 2000); err != ErrNoSession {
		t.Fatalf("Reconnect unknown err = %v, want ErrNoSession", err)
	}
}

func TestLargeScaleConcurrentTouchAndExpire(t *testing.T) {
	const shards = 16
	const perShard = 6250 // 100k sessions total
	tracker := newTestTracker(t)

	var createWG sync.WaitGroup
	for shard := 0; shard < shards; shard++ {
		createWG.Add(1)
		go func(shard int) {
			defer createWG.Done()
			base := int64(shard * perShard)
			for i := 0; i < perShard; i++ {
				id := base + int64(i) + 1
				timeout := int64(2000 + (i%19)*1000) // 2000..20000
				if _, _, err := tracker.CreateSession(id, timeout, 0); err != nil {
					t.Errorf("CreateSession(%d): %v", id, err)
					return
				}
			}
		}(shard)
	}
	createWG.Wait()

	if got := tracker.SessionCount(); got != shards*perShard {
		t.Fatalf("SessionCount = %d, want %d", got, shards*perShard)
	}

	// Concurrent renewals across three rounds; every touch must stay O(1)
	// and never lose or duplicate a session.
	var touchWG sync.WaitGroup
	for round := 1; round <= 3; round++ {
		now := int64(round * 1500)
		for shard := 0; shard < shards; shard++ {
			touchWG.Add(1)
			go func(shard, round int) {
				defer touchWG.Done()
				base := int64(shard * perShard)
				for i := 0; i < perShard; i++ {
					id := base + int64(i) + 1
					if _, err := tracker.TouchSession(id, now); err != nil {
						t.Errorf("TouchSession(%d): %v", id, err)
						return
					}
				}
			}(shard, round)
		}
	}
	touchWG.Wait()

	if got := tracker.SessionCount(); got != shards*perShard {
		t.Fatalf("SessionCount after renewals = %d, want %d", got, shards*perShard)
	}

	// Bucket accounting must be consistent: entries in buckets equal sessions.
	tracker.mu.Lock()
	bucketTotal := 0
	for _, bucket := range tracker.buckets {
		bucketTotal += len(bucket)
	}
	tracker.mu.Unlock()
	if bucketTotal != shards*perShard {
		t.Fatalf("bucket entries = %d, want %d", bucketTotal, shards*perShard)
	}

	// After every possible deadline has passed, all sessions expire in one sweep.
	expired := tracker.Expire(1_000_000)
	if len(expired) != shards*perShard {
		t.Fatalf("expired = %d, want %d", len(expired), shards*perShard)
	}
	if tracker.SessionCount() != 0 || len(tracker.Expire(1_000_000)) != 0 {
		t.Fatal("tracker not empty after full expiry sweep")
	}
}

func BenchmarkTouchSession(b *testing.B) {
	tracker, _ := NewSessionTracker(1000, 2000, 20000)
	for i := 0; i < 100_000; i++ {
		_, _, _ = tracker.CreateSession(int64(i+1), 10000, 0)
	}
	b.ResetTimer()
	b.RunParallel(func(pb *testing.PB) {
		var i int64
		for pb.Next() {
			id := (i % 100_000) + 1
			i++
			if _, err := tracker.TouchSession(id, 5000+i); err != nil {
				b.Fatal(err)
			}
		}
	})
}
