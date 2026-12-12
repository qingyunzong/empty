package banfilter_test

import (
	"fmt"
	"os"
	"time"

	"prescreen.local/ps-c0f308f9dd/banfilter"
)

func Example() {
	dir, err := os.MkdirTemp("", "banfilter-example-*")
	if err != nil {
		panic(err)
	}
	defer os.RemoveAll(dir)
	filter, err := banfilter.Open(dir,
		banfilter.WithSyncInterval(5*time.Millisecond),
		banfilter.WithCompactAt(32<<20),
	)
	if err != nil {
		panic(err)
	}
	defer filter.Close()

	// Ban an entity for one hour.
	if err := filter.Ban("ip:192.0.2.10", time.Hour); err != nil {
		panic(err)
	}
	// Ban until an absolute unban timestamp.
	if err := filter.BanUntil("user:42", time.Now().Add(24*time.Hour)); err != nil {
		panic(err)
	}
	// Permanent ban (zero time).
	if err := filter.BanUntil("asn:64500", time.Time{}); err != nil {
		panic(err)
	}

	// Hot-path lookup; allocation-free.
	if filter.IsBanned("ip:192.0.2.10") {
		fmt.Println("blocked")
	}

	// Early unban: a persistent tombstone prevents resurrection after
	// restart even if an older ban frame exists in the WAL.
	if err := filter.Unban("ip:192.0.2.10"); err != nil {
		panic(err)
	}

	// Batch-expire stale entries; expiry itself needs no WAL writes.
	removed := filter.CleanExpired()

	// Make every preceding write power-loss durable before a checkpoint.
	if err := filter.Sync(); err != nil {
		panic(err)
	}
	fmt.Printf("released %d stale bans, active=%d\n", removed, filter.Len())

	// Reopen after any crash: snapshot + WAL replay reconstructs the exact
	// active set, truncating any half-written final frame.
	restarted, err := banfilter.Open(dir)
	if err != nil {
		panic(err)
	}
	defer restarted.Close()
	fmt.Println(restarted.IsBanned("ip:192.0.2.10"))
	// Output:
	// blocked
	// released 0 stale bans, active=2
	// false
}
