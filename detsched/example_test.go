package detsched_test

import (
	"fmt"
	"os"
	"path/filepath"

	"prescreen.local/ps-9b79329650/detsched"
)

// ExampleEndToEnd shows the full deterministic flow: sequence and persist a
// concurrent batch, execute it under the dependency scheduler, then replay the
// log on a fresh node and prove the final state is byte-identical.
func Example() {
	dir, err := os.MkdirTemp("", "detsched-example")
	if err != nil {
		panic(err)
	}
	defer os.RemoveAll(dir)
	path := filepath.Join(dir, "seq.log")

	// 1. Sequence the concurrently arriving batch into the immutable log.
	log, err := detsched.OpenLog(path, detsched.WithSync(false))
	if err != nil {
		panic(err)
	}
	batch := []detsched.Record{
		{Writes: []detsched.KV{{Key: []byte("acct/1"), Value: []byte("100")}}},
		{Reads: [][]byte{[]byte("acct/1")}, Writes: []detsched.KV{{Key: []byte("acct/1"), Value: []byte("80")}}},
		{Reads: [][]byte{[]byte("acct/1")}, Writes: []detsched.KV{{Key: []byte("acct/2"), Value: []byte("20")}}},
	}
	recs, err := log.AppendBatch(batch)
	if err != nil {
		panic(err)
	}
	if err := log.Close(); err != nil {
		panic(err)
	}

	// 2. Live execution under the dependency lock-queue scheduler.
	live := detsched.NewStore()
	stats := detsched.NewScheduler(live, 4).Execute(recs)
	liveSnapshot := live.Snapshot()

	// 3. A different node replays the same log from an empty origin.
	replaySnapshot, err := detsched.VerifyReplay(path, 2, []int{1, 2, 8}, liveSnapshot)
	if err != nil {
		panic(err)
	}

	v, _ := live.Get([]byte("acct/1"))
	fmt.Printf("acct/1=%s\n", v)
	fmt.Printf("transactions=%d edges=%d replayMatchesLive=%v\n",
		stats.Transactions, stats.Edges, string(replaySnapshot) == string(liveSnapshot))
	// Output:
	// acct/1=80
	// transactions=3 edges=2 replayMatchesLive=true
}
