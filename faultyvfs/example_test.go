package faultyvfs_test

import (
	"fmt"

	"prescreen.local/ps-45bd19bbf6/faultyvfs"
)

// Example shows writing a small WAL without a directory fsync and then
// inspecting the legal crash images to expose the missing Dir Sync.
func Example() {
	vfs := faultyvfs.New(faultyvfs.Options{})

	wal, err := vfs.OpenFile("/wal", faultyvfs.O_CREATE|faultyvfs.O_RDWR)
	if err != nil {
		panic(err)
	}
	frame := faultyvfs.EncodeLogFrame(0, []byte("hello"))
	if _, err := wal.Write(frame); err != nil {
		panic(err)
	}
	// Data is fsync'ed, but the parent directory entry is never synced.
	if err := wal.Sync(); err != nil {
		panic(err)
	}

	report := vfs.Crash(faultyvfs.CrashOptions{Seed: 1})
	clean := report.Images[0]

	fmt.Printf("clean mode keeps entry: %v\n", clean.Exists("/wal"))

	// Locate points at the exact unsynchronized operation.
	for _, op := range report.Locate("/wal") {
		if op.Kind == faultyvfs.OpCreate {
			fmt.Println("root cause: unsynced create of /wal")
		}
	}

	// Output:
	// clean mode keeps entry: false
	// root cause: unsynced create of /wal
}
