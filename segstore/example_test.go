package segstore_test

import (
	"bytes"
	"fmt"
	"io"
	"os"
	"time"

	"prescreen.local/ps-04b250d491/segstore"
)

func Example() {
	dir, err := os.MkdirTemp("", "segstore-example-*")
	if err != nil {
		fmt.Println("mkdir:", err)
		return
	}
	defer os.RemoveAll(dir)

	store, err := segstore.Open(dir, segstore.Options{SweepInterval: 50 * time.Millisecond})
	if err != nil {
		fmt.Println("open:", err)
		return
	}

	if _, err := store.CreateSegment("user-1", bytes.NewReader([]byte("segment bytes"))); err != nil {
		fmt.Println("create:", err)
		return
	}

	view, err := store.AcquireView()
	if err != nil {
		fmt.Println("view:", err)
		return
	}
	handle, err := view.Open("user-1")
	if err != nil {
		fmt.Println("open segment:", err)
		return
	}
	data, _ := io.ReadAll(handle.File())
	handle.Close()
	view.Close()
	fmt.Printf("read: %s\n", data)

	// Eviction is deferred: the file is unlinked only after the new
	// manifest is durable and every pinning view/handle is released.
	if err := store.EvictSegment("user-1"); err != nil {
		fmt.Println("evict:", err)
		return
	}
	if err := store.Close(); err != nil {
		fmt.Println("close:", err)
		return
	}

	// Reopening runs orphan reconciliation and never loses a file still
	// referenced by the recovered manifest.
	recovered, err := segstore.Open(dir, segstore.Options{})
	if err != nil {
		fmt.Println("reopen:", err)
		return
	}
	defer recovered.Close()

	if err := recovered.Audit(); err != nil {
		fmt.Println("audit:", err)
		return
	}
	fmt.Println("audit: clean")
	// Output:
	// read: segment bytes
	// audit: clean
}
