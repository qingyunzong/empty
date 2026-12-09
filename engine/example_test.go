package engine_test

import (
	"context"
	"fmt"
	"os"

	"prescreen.local/ps-4f67a2d7ad/engine"
)

func exampleTempDir() string {
	dir, err := os.MkdirTemp("", "engine-example-*")
	if err != nil {
		panic(err)
	}
	return dir
}

// ExampleEngine_Commit shows the importable exactly-once workflow: open a
// persistent engine, commit a request ID, and retry the same ID after a
// simulated upstream timeout or process restart.
func ExampleEngine_Commit() {
	dir := exampleTempDir()
	e, err := engine.Open(context.Background(), engine.Options{Dir: dir, TableSize: 10000})
	if err != nil {
		panic(err)
	}
	defer e.Close()

	payload := engine.Write{Key: "user:42", Value: []byte("balance=100")}.Encode()

	first, err := e.Commit(context.Background(), "order-REQ-0001", payload)
	if err != nil {
		panic(err)
	}
	fmt.Printf("first commit seq=%d\n", first.Seq)

	// Upstream times out and retries the same request ID.
	retry, err := e.Commit(context.Background(), "order-REQ-0001", payload)
	if err != nil {
		panic(err)
	}
	fmt.Printf("retry commit seq=%d same=%v\n", retry.Seq, retry.Seq == first.Seq && retry.Offset == first.Offset)

	// A restart would rebuild the index from snapshot + WAL tail; the same
	// retry still returns the original receipt.
	if err := e.Close(); err != nil {
		panic(err)
	}
	e2, err := engine.Open(context.Background(), engine.Options{Dir: dir, TableSize: 10000})
	if err != nil {
		panic(err)
	}
	defer e2.Close()
	afterRestart, err := e2.Commit(context.Background(), "order-REQ-0001", payload)
	if err != nil {
		panic(err)
	}
	fmt.Printf("after restart seq=%d same=%v\n", afterRestart.Seq, afterRestart.Seq == first.Seq)

	// Output:
	// first commit seq=1
	// retry commit seq=1 same=true
	// after restart seq=1 same=true
}
