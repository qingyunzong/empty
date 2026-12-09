package flipcommit_test

import (
	"context"
	"fmt"
	"os"
	"path/filepath"
	"sync"
	"testing"
)

// TestConcurrentMerges serializes G disjoint compactions through one engine
// and proves the final manifest/histogram/log are the exact fold of all
// committed merges. Run under -race.
func TestConcurrentMerges(t *testing.T) {
	const groups = 16
	const seedCount = 2 * groups

	root := t.TempDir()
	engine := openEngine(t, root, nil)

	seed := make([]tcShard, seedCount)
	expectedTotals := make([]uint64, testBuckets)
	for index := 0; index < seedCount; index++ {
		counts := bucketVec(map[int]uint64{index % testBuckets: uint64(1000 + index)})
		seed[index] = tcShard{
			name:    fmt.Sprintf("seed-%02d.sst", index),
			content: fmt.Sprintf("seed-payload-%02d", index),
			minKey:  fmt.Sprintf("k%02d", index),
			maxKey:  fmt.Sprintf("k%02d-z", index),
			counts:  counts,
		}
		for bucket, value := range counts {
			expectedTotals[bucket] += value
		}
	}
	mustMerge(t, engine, buildRequest(nil, seed, nil))

	newShardsByGroup := make([][]tcShard, groups)
	for group := 0; group < groups; group++ {
		shards := []tcShard{
			{
				name:    fmt.Sprintf("merge-%02d-a.sst", group),
				content: fmt.Sprintf("merge-%02d-a", group),
				minKey:  fmt.Sprintf("m%02d-a", group),
				maxKey:  fmt.Sprintf("m%02d-a-z", group),
				counts:  bucketVec(map[int]uint64{(2 * group) % testBuckets: uint64(50 + group)}),
			},
			{
				name:    fmt.Sprintf("merge-%02d-b.sst", group),
				content: fmt.Sprintf("merge-%02d-b", group),
				minKey:  fmt.Sprintf("m%02d-b", group),
				maxKey:  fmt.Sprintf("m%02d-b-z", group),
				counts:  bucketVec(map[int]uint64{(2*group + 1) % testBuckets: uint64(70 + group)}),
			},
		}
		newShardsByGroup[group] = shards
		for _, shard := range shards {
			for bucket, value := range shard.counts {
				expectedTotals[bucket] += value
			}
		}
		for _, seedIndex := range []int{2 * group, 2*group + 1} {
			for bucket, value := range seed[seedIndex].counts {
				expectedTotals[bucket] -= value
			}
		}
	}

	var wg sync.WaitGroup
	errCh := make(chan error, groups)
	for group := 0; group < groups; group++ {
		group := group
		wg.Add(1)
		go func() {
			defer wg.Done()
			retire := []string{
				fmt.Sprintf("tables/seed-%02d.sst", 2*group),
				fmt.Sprintf("tables/seed-%02d.sst", 2*group+1),
			}
			_, err := engine.Merge(context.Background(),
				buildRequest(retire, newShardsByGroup[group], nil))
			if err != nil {
				errCh <- fmt.Errorf("group %d: %w", group, err)
			}
		}()
	}
	wg.Wait()
	close(errCh)
	for err := range errCh {
		t.Fatal(err)
	}

	report, err := engine.Reconcile(context.Background())
	if err != nil {
		t.Fatalf("reconcile: %v", err)
	}
	if report.ReplayedCommits != groups+1 {
		t.Fatalf("commits = %d, want %d", report.ReplayedCommits, groups+1)
	}

	manifest := engine.CurrentManifest()
	if manifest.Version != uint64(groups+1) {
		t.Fatalf("manifest version = %d, want %d", manifest.Version, groups+1)
	}
	if len(manifest.Shards) != seedCount {
		t.Fatalf("live shards = %d, want %d (32 seeds - 32 retired + 32 new)", len(manifest.Shards), seedCount)
	}
	histogram := engine.Histogram()
	if histogram.Version != manifest.Version {
		t.Fatalf("hist version %d != manifest version %d", histogram.Version, manifest.Version)
	}
	if !equalUint64Test(histogram.Buckets, expectedTotals) {
		t.Fatalf("concurrent histogram = %v\nwant %v", histogram.Buckets, expectedTotals)
	}

	verify, err := engine.Verify(context.Background())
	if err != nil || !verify.OK {
		t.Fatalf("verify failed: err=%v report=%+v", err, verify)
	}

	// Every manifest path must exist and no extra table files may remain.
	live := make(map[string]bool)
	for _, shard := range manifest.Shards {
		live[shard.Path] = true
	}
	tableEntries, err := os.ReadDir(filepath.Join(root, "tables"))
	if err != nil {
		t.Fatal(err)
	}
	for _, entry := range tableEntries {
		rel := "tables/" + entry.Name()
		if !live[rel] {
			t.Fatalf("unexpected table file after concurrent merges: %s", rel)
		}
	}
	for path := range live {
		if _, err := os.Stat(filepath.Join(root, filepath.FromSlash(path))); err != nil {
			t.Fatalf("missing live artifact %s: %v", path, err)
		}
	}

	// Restart under race and re-verify the folded state.
	if err := engine.Close(); err != nil {
		t.Fatal(err)
	}
	reopened := openEngine(t, root, nil)
	verify, err = reopened.Verify(context.Background())
	if err != nil || !verify.OK {
		t.Fatalf("post-restart verify: err=%v report=%+v", err, verify)
	}
	if got := reopened.Histogram().Buckets; !equalUint64Test(got, expectedTotals) {
		t.Fatalf("post-restart histogram = %v want %v", got, expectedTotals)
	}
}

// TestConcurrentMergeAndReconcile hammers merges while reconciliation and
// verification run concurrently; the mutex must serialize everything and
// the final state must still verify.
func TestConcurrentMergeAndReconcile(t *testing.T) {
	const writers = 8
	const iterations = 6

	root := t.TempDir()
	engine := openEngine(t, root, nil)
	mustMerge(t, engine, buildRequest(nil, seedShards(), nil))

	var wg sync.WaitGroup
	errCh := make(chan error, writers+2)

	for writer := 0; writer < writers; writer++ {
		writer := writer
		wg.Add(1)
		go func() {
			defer wg.Done()
			for iteration := 0; iteration < iterations; iteration++ {
				shards := []tcShard{
					{
						name:    fmt.Sprintf("w%d-i%d.sst", writer, iteration),
						content: fmt.Sprintf("w%d-i%d", writer, iteration),
						minKey:  "w",
						maxKey:  "z",
						counts:  bucketVec(map[int]uint64{(writer + iteration) % testBuckets: 1}),
					},
				}
				if _, err := engine.Merge(context.Background(), buildRequest(nil, shards, nil)); err != nil {
					errCh <- fmt.Errorf("writer %d iter %d: %w", writer, iteration, err)
					return
				}
			}
		}()
	}

	for reader := 0; reader < 2; reader++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for i := 0; i < 50; i++ {
				if _, err := engine.Reconcile(context.Background()); err != nil {
					errCh <- fmt.Errorf("reconciler: %w", err)
					return
				}
				if _, err := engine.Verify(context.Background()); err != nil {
					errCh <- fmt.Errorf("verifier: %w", err)
					return
				}
			}
		}()
	}

	wg.Wait()
	close(errCh)
	for err := range errCh {
		t.Fatal(err)
	}

	verify, err := engine.Verify(context.Background())
	if err != nil || !verify.OK {
		t.Fatalf("final verify: err=%v report=%+v", err, verify)
	}
	records, err := engine.LogRecords()
	if err != nil {
		t.Fatal(err)
	}
	if len(records) != 1+writers*iterations {
		t.Fatalf("records = %d, want %d", len(records), 1+writers*iterations)
	}
}

func equalUint64Test(a, b []uint64) bool {
	if len(a) != len(b) {
		return false
	}
	for i := range a {
		if a[i] != b[i] {
			return false
		}
	}
	return true
}
