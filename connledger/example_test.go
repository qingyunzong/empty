package connledger_test

import (
	"errors"
	"fmt"
	"os"

	"prescreen.local/ps-18182dff9c/connledger"
)

func tempLedgerDir(pattern string) string {
	dir, err := os.MkdirTemp("", pattern)
	if err != nil {
		panic(err)
	}
	return dir
}

func Example() {
	dir := tempLedgerDir("connledger-example-*")
	defer os.RemoveAll(dir)

	l, err := connledger.Open(dir, connledger.Config{
		Sync:           connledger.SyncInterval,
		SyncIntervalMS: 10,
		Shards:         16,
	})
	if err != nil {
		panic(err)
	}
	defer func() { _ = l.Close() }()

	if err := l.SetLimit("tenant-a", 2); err != nil {
		panic(err)
	}

	fmt.Println(l.Acquire("tenant-a", "conn-1")) // ok
	fmt.Println(l.Acquire("tenant-a", "conn-2")) // ok
	err = l.Acquire("tenant-a", "conn-3")
	fmt.Println(errors.Is(err, connledger.ErrLimitExceeded))

	_ = l.Release("tenant-a", "conn-1") // frees a slot
	fmt.Println(l.Acquire("tenant-a", "conn-3"))
	fmt.Println(l.Active("tenant-a"))

	// A duplicate release never drives the count negative.
	_ = l.Release("tenant-a", "conn-1")
	_ = l.Release("tenant-a", "conn-1")
	fmt.Println(l.Active("tenant-a"))

	// Output:
	// <nil>
	// <nil>
	// true
	// <nil>
	// 2
	// 2
}

func ExampleLedger_EnforceLimit() {
	dir := tempLedgerDir("connledger-enforce-*")
	defer os.RemoveAll(dir)
	l, err := connledger.Open(dir, connledger.Config{Sync: connledger.SyncNever})
	if err != nil {
		panic(err)
	}
	defer func() { _ = l.Close() }()

	for i := 0; i < 5; i++ {
		_ = l.Acquire("t", fmt.Sprintf("c%d", i))
	}
	_ = l.SetLimit("t", 2)
	evicted, err := l.EnforceLimit("t")
	if err != nil {
		panic(err)
	}
	fmt.Println(evicted, l.Active("t"))

	// Output: 3 2
}
