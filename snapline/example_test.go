package snapline_test

import (
	"fmt"
	"os"

	"prescreen.local/ps-a8c0299b87/snapline"
)

// ExampleManager shows the typical clone lifecycle: sealed segments are
// committed into snapshots, base segments stay protected while any clone
// references them, and releasing the last clone cascades physical reclamation.
func ExampleManager() {
	root, err := os.MkdirTemp("", "snapline-example-*")
	if err != nil {
		panic(err)
	}
	defer os.RemoveAll(root)

	m, err := snapline.Open(root)
	if err != nil {
		panic(err)
	}
	defer m.Close()

	// Write and seal two base segments. NewSegment pins each segment so a
	// concurrent GC cannot delete an in-flight write.
	baseA, pathA, err := m.NewSegment()
	if err != nil {
		panic(err)
	}
	if err := os.WriteFile(pathA, []byte("A"), 0o644); err != nil {
		panic(err)
	}
	baseB, pathB, err := m.NewSegment()
	if err != nil {
		panic(err)
	}
	if err := os.WriteFile(pathB, []byte("B"), 0o644); err != nil {
		panic(err)
	}

	// Commit a root snapshot, then release the creation pins: the
	// snapshot references now protect the segments.
	if err := m.CreateSnapshot("root", "", []snapline.SegmentID{baseA, baseB}); err != nil {
		panic(err)
	}
	if err := m.Unpin(baseA); err != nil {
		panic(err)
	}
	if err := m.Unpin(baseB); err != nil {
		panic(err)
	}

	// Clone the root. The clone manifest flattens the parent's segments.
	if err := m.CreateSnapshot("clone", "root", []snapline.SegmentID{baseA, baseB}); err != nil {
		panic(err)
	}

	// Releasing the root deletes nothing: the clone still references both.
	if _, err := m.Release("root"); err != nil {
		panic(err)
	}
	fmt.Println("baseA protected after root release:", m.Graph().IsProtected(baseA))
	fmt.Println("baseB protected after root release:", m.Graph().IsProtected(baseB))

	// Releasing the last clone cascades both segment files away.
	gc, err := m.Release("clone")
	if err != nil {
		panic(err)
	}
	fmt.Printf("cascaded segments: %d\n", len(gc.Segments))
	fmt.Println("protected segments left:", len(m.Graph().ProtectedSegments()))

	// Output:
	// baseA protected after root release: true
	// baseB protected after root release: true
	// cascaded segments: 2
	// protected segments left: 0
}
