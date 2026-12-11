package prefixrt_test

import (
	"fmt"
	"os"
	"time"

	"prescreen.local/ps-a7189b3dfa/prefixrt"
)

func Example() {
	dir, err := os.MkdirTemp("", "prefixrt-example-*")
	if err != nil {
		panic(err)
	}
	defer os.RemoveAll(dir)
	// SyncInterval groups fsyncs for high update throughput; use SyncAlways
	// when every committed call must survive a power loss.
	tbl, err := prefixrt.Open(dir,
		prefixrt.WithSyncMode(prefixrt.SyncInterval),
		prefixrt.WithSyncInterval(2*time.Millisecond),
		prefixrt.WithSweeper(time.Second),
	)
	if err != nil {
		panic(err)
	}
	defer tbl.Close()

	p1 := prefixrt.MustParsePrefix("10.0.0.0/8")
	p2 := prefixrt.MustParsePrefix("10.2.0.0/16")
	if err := tbl.Upsert(prefixrt.Route{Prefix: p1, NextHop: "spine-a"}); err != nil {
		panic(err)
	}

	// A batch is atomic: all-or-nothing in memory and on crash recovery.
	err = tbl.Batch([]prefixrt.Op{
		prefixrt.Upsert(prefixrt.Route{Prefix: p2, NextHop: "spine-b"}),
		prefixrt.SwitchNextHop("spine-a", "spine-c"),
	})
	if err != nil {
		panic(err)
	}

	var r prefixrt.Route
	if tbl.LookupTo("10.2.3.4", &r) {
		fmt.Println("lpm:", r.Prefix.String(), "->", r.NextHop)
	}
	if err := tbl.Snapshot(); err != nil {
		panic(err)
	}
	// Output: lpm: 10.2.0.0/16 -> spine-b
}
