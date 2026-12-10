package mvcc_test

import (
	"fmt"

	mvcc "prescreen.local/ps-92561f09ad"
)

func ExampleIndex() {
	idx := mvcc.New()
	defer idx.Close()

	_ = idx.Put("key", "v1")
	snapshot := idx.Snapshot()
	defer snapshot.Close()

	_ = idx.Put("key", "v2")

	old, _ := snapshot.GetString("key")
	current, _ := idx.GetString("key")
	fmt.Println(old, current, snapshot.Seq() == 1)
	// Output: v1 v2 true
}
