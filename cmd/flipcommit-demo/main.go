// Command flipcommit-demo exercises the flipcommit package end to end:
// it seeds three old tables, runs one concurrent-style compaction that
// retires two of them into two new shards, reconciles and verifies the
// manifest/histogram sync, then prints the resulting state.
//
// Run:
//
//	go run ./cmd/flipcommit-demo -root ./demo-data
package main

import (
	"context"
	"flag"
	"fmt"
	"os"
	"path/filepath"

	"prescreen.local/ps-5ccd1f8de7/flipcommit"
)

const buckets = 8

type demoShard struct {
	name    string
	payload string
	counts  []uint64
}

func main() {
	root := flag.String("root", "./demo-data", "data directory for the flip commit engine")
	flag.Parse()

	ctx := context.Background()
	engine, err := flipcommit.Open(*root, flipcommit.Config{BucketCount: buckets})
	if err != nil {
		fatal("open engine", err)
	}
	defer engine.Close()

	seed := []demoShard{
		{"seed-a.sst", "seed-a", vec(map[int]uint64{0: 100, 1: 10})},
		{"seed-b.sst", "seed-b", vec(map[int]uint64{2: 200, 3: 20})},
		{"seed-c.sst", "seed-c", vec(map[int]uint64{4: 300, 5: 30})},
	}
	if engine.CurrentManifest().Version == 0 {
		if _, err := engine.Merge(ctx, request(nil, seed)); err != nil {
			fatal("seed merge", err)
		}
	}

	merged := []demoShard{
		{"new-x.sst", "new-x", vec(map[int]uint64{0: 110, 2: 210})},
		{"new-y.sst", "new-y", vec(map[int]uint64{4: 310, 6: 40})},
	}
	if engine.CurrentManifest().Version == 1 {
		result, err := engine.Merge(ctx, request([]string{"tables/seed-a.sst", "tables/seed-b.sst"}, merged))
		if err != nil {
			fatal("compaction merge", err)
		}
		fmt.Printf("committed manifest v%d with %d shards\n", result.Version, len(result.Manifest.Shards))
	}

	report, err := engine.Reconcile(ctx)
	if err != nil {
		fatal("reconcile", err)
	}
	verify, err := engine.Verify(ctx)
	if err != nil {
		fatal("verify", err)
	}
	hist := engine.Histogram()
	fmt.Printf("replayed_commits=%d final_version=%d hist_version=%d\n",
		report.ReplayedCommits, report.FinalVersion, hist.Version)
	fmt.Printf("histogram buckets=%v verify_ok=%v\n", hist.Buckets, verify.OK)
	if !verify.OK {
		fmt.Fprintf(os.Stderr, "verification failed: drift=%v missing=%v\n", verify.Drift, verify.MissingFiles)
		os.Exit(1)
	}
	fmt.Printf("layout root=%s\n", filepath.Clean(*root))
}

func request(retire []string, shards []demoShard) flipcommit.MergeRequest {
	return flipcommit.MergeRequest{
		Retire: retire,
		Build: func(staging string) ([]flipcommit.ShardSpec, error) {
			specs := make([]flipcommit.ShardSpec, 0, len(shards))
			for _, shard := range shards {
				if err := os.WriteFile(filepath.Join(staging, shard.name), []byte(shard.payload), 0o644); err != nil {
					return nil, err
				}
				specs = append(specs, flipcommit.ShardSpec{
					Name:   shard.name,
					File:   shard.name,
					Counts: append([]uint64(nil), shard.counts...),
				})
			}
			return specs, nil
		},
	}
}

func vec(entries map[int]uint64) []uint64 {
	out := make([]uint64, buckets)
	for index, value := range entries {
		out[index] = value
	}
	return out
}

func fatal(stage string, err error) {
	fmt.Fprintf(os.Stderr, "%s: %v\n", stage, err)
	os.Exit(1)
}
