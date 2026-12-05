package hotkey_test

import (
	"fmt"

	"prescreen.local/ps-1903ade750"
)

func ExampleSpaceSaving() {
	ss := hotkey.NewSpaceSaving(5)
	for _, key := range []string{"alpha", "alpha", "alpha", "beta", "beta", "gamma"} {
		ss.Update(key)
	}
	for _, item := range ss.TopK(3) {
		fmt.Printf("%s=%d\n", item.Key, item.Count)
	}
	// Output:
	// alpha=3
	// beta=2
	// gamma=1
}

func ExampleCountMinSketch_merge() {
	nodeA := hotkey.NewConservativeCountMinSketch(4, 1024)
	nodeB := hotkey.NewConservativeCountMinSketch(4, 1024)
	for i := 0; i < 1000; i++ {
		nodeA.Update("cache-key-007")
	}
	for i := 0; i < 250; i++ {
		nodeB.Update("cache-key-007")
	}
	merged := hotkey.NewConservativeCountMinSketch(4, 1024)
	_ = merged.Merge(nodeA)
	_ = merged.Merge(nodeB)
	fmt.Println(merged.Estimate("cache-key-007"))
	// Output:
	// 1250
}
