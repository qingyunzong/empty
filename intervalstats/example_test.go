package intervalstats_test

import (
	"errors"
	"fmt"
	"os"

	"prescreen.local/ps-93b7c0d266/intervalstats"
)

func Example() {
	dir, err := os.MkdirTemp("", "intervalstats-example")
	if err != nil {
		panic(err)
	}
	defer os.RemoveAll(dir)
	s, err := intervalstats.Open(dir, nil)
	if err != nil {
		panic(err)
	}
	defer s.Close()

	v1, _ := s.Add("cpu.host1", 30)
	v2, _ := s.Add("cpu.host2", 45)
	v3, _ := s.Add("cpu.host1", 12)

	// Historical interval sums at any snapshot version.
	sum, _ := s.RangeSum(v1, "cpu.", "cpu~")
	fmt.Println("v1 cpu total:", sum)
	sum, _ = s.RangeSum(v3, "cpu.", "cpu~")
	fmt.Println("v3 cpu total:", sum)
	sum, _ = s.RangeSum(v2, "", "")
	fmt.Println("v2 grand total:", sum)

	// Discard history below v2; older versions report ErrVersionPruned.
	s.Prune(v2)
	if _, err := s.RangeSum(v1, "", ""); errors.Is(err, intervalstats.ErrVersionPruned) {
		fmt.Println("v1:", err)
	}
	// Output:
	// v1 cpu total: 30
	// v3 cpu total: 87
	// v2 grand total: 75
	// v1: intervalstats: requested version has been pruned (version 1, horizon 2)
}
