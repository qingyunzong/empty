package segmentpool_test

import (
	"context"
	"fmt"
	"os"
	"time"

	segmentpool "prescreen.local/ps-7b16d6f170"
)

func ExamplePool() {
	dir, err := os.MkdirTemp("", "segmentpool-example")
	if err != nil {
		fmt.Println("error:", err)
		return
	}
	defer os.RemoveAll(dir)

	cfg := segmentpool.Config{
		Dir:            dir,
		SegmentSize:    8 * 1024,
		PoolTarget:     2,
		SpareWait:      50 * time.Millisecond,
		RefillInterval: 5 * time.Millisecond,
	}
	p, _, err := segmentpool.OpenWithRecovery(cfg)
	if err != nil {
		fmt.Println("error:", err)
		return
	}
	defer p.Close()

	ctx, cancel := context.WithTimeout(context.Background(), time.Second)
	defer cancel()
	if err := p.WaitForReady(ctx, cfg.PoolTarget); err != nil {
		fmt.Println("error:", err)
		return
	}
	if _, err := p.Append([]byte("hello")); err != nil {
		fmt.Println("error:", err)
		return
	}
	res, err := p.Rollover()
	if err != nil {
		fmt.Println("error:", err)
		return
	}
	var records int
	if err := p.Replay(func(segmentpool.Record) error {
		records++
		return nil
	}); err != nil {
		fmt.Println("error:", err)
		return
	}
	fmt.Printf("records=%d prewarmed=%v fallback=%v\n", records, res.UsedPrewarmed, res.SynchronousFallback)

	// Output:
	// records=1 prewarmed=true fallback=false
}
