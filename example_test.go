package dedup_test

import (
	"fmt"
	"os"
	"time"

	dedup "prescreen.local/ps-2036cec213"
)

func Example() {
	dir, _ := os.MkdirTemp("", "dedup-example-")
	defer os.RemoveAll(dir)

	ledger, err := dedup.Open(dir)
	if err != nil {
		panic(err)
	}
	defer ledger.Close()

	expires := time.Now().Add(24 * time.Hour)
	first, _ := ledger.Allow("order:20261212:42", expires)
	duplicate, _ := ledger.Allow("order:20261212:42", expires)
	fmt.Println(first, duplicate)
	// Output: true false
}
