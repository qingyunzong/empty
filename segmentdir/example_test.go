package segmentdir_test

import (
	"fmt"
	"os"

	"prescreen.local/ps-5676e2822f/segmentdir"
)

func Example() {
	dir, err := os.MkdirTemp("", "segdir-example-*")
	if err != nil {
		fmt.Println("temp error:", err)
		return
	}
	defer os.RemoveAll(dir)
	d, err := segmentdir.Open(dir, segmentdir.Config{SyncAlways: true})
	if err != nil {
		fmt.Println("open error:", err)
		return
	}
	defer d.Close()

	// Register two disjoint immutable segments.
	a, err := d.Register(segmentdir.NewSegment{
		File: "seg-a", MinKey: []byte("a"), MaxKey: []byte("m"), Size: 100,
	})
	if err != nil {
		fmt.Println("register error:", err)
		return
	}
	_, _ = d.Register(segmentdir.NewSegment{
		File: "seg-b", MinKey: []byte("n"), MaxKey: []byte("z"), Size: 200,
	})

	// Take a snapshot; it pins every segment until Release.
	snap, err := d.Snapshot()
	if err != nil {
		fmt.Println("snapshot error:", err)
		return
	}
	fmt.Println("pinned segments:", len(snap.Segments()))

	// Atomically merge segment a into a new covering segment. The obsolete
	// segment cannot be reclaimed while the snapshot still references it.
	merged, err := d.Commit(
		[]segmentdir.NewSegment{{
			File: "seg-m", MinKey: []byte("a"), MaxKey: []byte("m"), Size: 90,
		}},
		[]uint64{a.ID},
	)
	if err != nil {
		fmt.Println("commit error:", err)
		return
	}
	snap.Release()
	fmt.Println("merged id:", merged[0].ID)

	if seg, ok := d.Lookup([]byte("g")); ok {
		fmt.Println("lookup g ->", seg.File)
	}
	// Output:
	// pinned segments: 2
	// merged id: 3
	// lookup g -> seg-m
}
