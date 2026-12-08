package deletion_test

import (
	"fmt"
	"os"

	"prescreen.local/ps-df82dcd914/deletion"
)

func Example() {
	dir, err := os.MkdirTemp("", "deletion-example")
	if err != nil {
		fmt.Println("temp:", err)
		return
	}
	defer os.RemoveAll(dir)

	store, err := deletion.Open(dir, nil)
	if err != nil {
		fmt.Println("open:", err)
		return
	}

	// A batch delete is one CRC-framed, fsynced WAL append.
	if _, err := store.DeleteMany("row-group-42", []uint32{3, 17, 17, 256}); err != nil {
		fmt.Println("delete:", err)
		return
	}

	deleted, _ := store.IsDeleted("row-group-42", 17)
	count, _ := store.DeletedCount("row-group-42")
	version, _ := store.BlockVersion("row-group-42")

	// Readers keep an immutable historical view even as writers continue.
	snap, _ := store.Snapshot()
	_, _ = store.Delete("row-group-42", 18)
	liveNow, _ := store.IsDeleted("row-group-42", 18)

	fmt.Println("17 deleted:", deleted)
	fmt.Println("18 live at snapshot:", !snap.IsDeleted("row-group-42", 18))
	fmt.Println("count:", count)
	fmt.Println("version:", version)
	fmt.Println("18 deleted now:", liveNow)

	if err := store.Close(); err != nil {
		fmt.Println("close:", err)
	}
	// Output:
	// 17 deleted: true
	// 18 live at snapshot: true
	// count: 3
	// version: 1
	// 18 deleted now: true
}
