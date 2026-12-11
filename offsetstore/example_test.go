package offsetstore_test

import (
	"fmt"
	"os"

	offsetstore "prescreen.local/ps-bfac4483cd/offsetstore"
)

func Example() {
	dir := "example-offsets"
	defer os.RemoveAll(dir)

	s, err := offsetstore.Open(dir, offsetstore.WithAutoSnapshot(64<<20))
	if err != nil {
		panic(err)
	}
	defer s.Close()

	// Durable commit: returns after fsync; survives kill -9 and power loss.
	if err := s.Commit("order-service", "orders", 0, 1024); err != nil {
		panic(err)
	}

	// High-throughput commit: survives process death immediately;
	// power-loss durable at the next background flush or Flush().
	if err := s.CommitAsync("order-service", "orders", 1, 2048); err != nil {
		panic(err)
	}
	if err := s.Flush(); err != nil {
		panic(err)
	}

	// Rewind a partition to a timestamp-derived position.
	resolver := func(group, topic string, partition int32, unixMilli int64) (int64, error) {
		return 512, nil // stand-in for a message-log timestamp index lookup
	}
	if err := s.ResetToTimestamp("order-service", "orders", 0, 1700000000000, resolver); err != nil {
		panic(err)
	}

	off, _ := s.Load("order-service", "orders", 0)
	fmt.Println(off)

	// Output: 512
}
