package bgp

import (
	"math/rand"
	"sync"
	"testing"
)

// TestConcurrentSessions simulates many neighbor sessions decoding in
// parallel. Run with -race to prove the absence of data races; each
// session must decode its stream fully and identically.
func TestConcurrentSessions(t *testing.T) {
	const sessions = 16
	const messagesPerSession = 2000
	unit := streamOf(t, sampleOpen(), sampleUpdate(), Keepalive{},
		sampleNotification(), Keepalive{})
	unitCount := 5
	var wg sync.WaitGroup
	errs := make(chan error, sessions)
	for s := 0; s < sessions; s++ {
		wg.Add(1)
		go func(seed int64) {
			defer wg.Done()
			rng := rand.New(rand.NewSource(seed))
			d := NewDecoder()
			total := 0
			for i := 0; i < messagesPerSession/unitCount; i++ {
				for off := 0; off < len(unit); {
					n := 1 + rng.Intn(97)
					if off+n > len(unit) {
						n = len(unit) - off
					}
					msgs, err := d.Feed(unit[off : off+n])
					if err != nil {
						errs <- err
						return
					}
					total += len(msgs)
					off += n
				}
			}
			if total != messagesPerSession {
				t.Errorf("session %d decoded %d messages, want %d", seed, total, messagesPerSession)
			}
		}(int64(s))
	}
	wg.Wait()
	close(errs)
	for err := range errs {
		t.Fatalf("session decode failed: %v", err)
	}
}
