package flipcommit_test

import (
	"context"
	"fmt"
	"os"
	"path/filepath"

	"prescreen.local/ps-5ccd1f8de7/flipcommit"
)

// ExampleEngine_Merge shows the importable commit/reconcile/cleanup flow.
func ExampleEngine_Merge() {
	root, err := os.MkdirTemp("", "flipcommit-example-")
	if err != nil {
		panic(err)
	}
	defer os.RemoveAll(root)

	engine, err := flipcommit.Open(root, flipcommit.Config{BucketCount: 4})
	if err != nil {
		panic(err)
	}
	defer engine.Close()

	request := flipcommit.MergeRequest{
		Build: func(stagingDir string) ([]flipcommit.ShardSpec, error) {
			if err := os.WriteFile(filepath.Join(stagingDir, "shard-0.sst"), []byte("payload"), 0o644); err != nil {
				return nil, err
			}
			return []flipcommit.ShardSpec{{
				Name:   "shard-0.sst",
				File:   "shard-0.sst",
				Counts: []uint64{10, 20, 30, 40},
			}}, nil
		},
	}
	result, err := engine.Merge(context.Background(), request)
	if err != nil {
		panic(err)
	}
	report, err := engine.Reconcile(context.Background())
	if err != nil {
		panic(err)
	}
	fmt.Printf("version=%d buckets=%v replayed=%d final=%d\n",
		result.Version, result.Histogram.Buckets, report.ReplayedCommits, report.FinalVersion)
	// Output: version=1 buckets=[10 20 30 40] replayed=1 final=1
}
