package flipcommit_test

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"os"
	"path/filepath"
	"reflect"
	"sort"
	"strconv"
	"strings"
	"testing"

	"prescreen.local/ps-5ccd1f8de7/flipcommit"
)

const testBuckets = 8

// tcShard is deterministic test input for one output shard.
type tcShard struct {
	name    string
	content string
	minKey  string
	maxKey  string
	counts  []uint64
}

func bucketVec(entries map[int]uint64) []uint64 {
	vec := make([]uint64, testBuckets)
	for index, value := range entries {
		vec[index] = value
	}
	return vec
}

// seedShards is the initial clean state: three old tables with disjoint
// key-point distributions.
func seedShards() []tcShard {
	return []tcShard{
		{
			name:    "seed-a.sst",
			content: "seed-a-payload-0001",
			minKey:  "a0",
			maxKey:  "a9",
			counts:  bucketVec(map[int]uint64{0: 100, 1: 10}),
		},
		{
			name:    "seed-b.sst",
			content: "seed-b-payload-0002",
			minKey:  "b0",
			maxKey:  "b9",
			counts:  bucketVec(map[int]uint64{2: 200, 3: 20}),
		},
		{
			name:    "seed-c.sst",
			content: "seed-c-payload-0003",
			minKey:  "c0",
			maxKey:  "c9",
			counts:  bucketVec(map[int]uint64{4: 300, 5: 30}),
		},
	}
}

// canonicalNewShards replaces seed-a and seed-b with two merged shards.
func canonicalNewShards() []tcShard {
	return []tcShard{
		{
			name:    "new-x.sst",
			content: "new-x-payload-v2",
			minKey:  "x0",
			maxKey:  "x9",
			counts:  bucketVec(map[int]uint64{0: 110, 2: 210}),
		},
		{
			name:    "new-y.sst",
			content: "new-y-payload-v2",
			minKey:  "y0",
			maxKey:  "y9",
			counts:  bucketVec(map[int]uint64{4: 310, 6: 40}),
		},
	}
}

func canonicalRetire() []string {
	return []string{"tables/seed-a.sst", "tables/seed-b.sst"}
}

// buildRequest turns deterministic shard specs into a MergeRequest. The
// optional controller is used to fire CutBuildWrite after the first shard
// file is written, so build-internal crashes leave a real half-product.
func buildRequest(retire []string, shards []tcShard, controller *flipcommit.FaultController) flipcommit.MergeRequest {
	return flipcommit.MergeRequest{
		Retire: retire,
		Build: func(stagingDir string) ([]flipcommit.ShardSpec, error) {
			specs := make([]flipcommit.ShardSpec, 0, len(shards))
			for index, shard := range shards {
				if index == 1 && controller != nil {
					if err := controller.Cut(flipcommit.CutBuildWrite); err != nil {
						return nil, err
					}
				}
				path := filepath.Join(stagingDir, shard.name)
				if err := os.WriteFile(path, []byte(shard.content), 0o644); err != nil {
					return nil, err
				}
				if file, err := os.Open(path); err == nil {
					_ = file.Sync()
					_ = file.Close()
				}
				specs = append(specs, flipcommit.ShardSpec{
					Name:   shard.name,
					File:   shard.name,
					MinKey: []byte(shard.minKey),
					MaxKey: []byte(shard.maxKey),
					Counts: append([]uint64(nil), shard.counts...),
				})
			}
			return specs, nil
		},
	}
}

func openEngine(t *testing.T, root string, controller *flipcommit.FaultController) *flipcommit.Engine {
	t.Helper()
	engine, err := flipcommit.Open(root, flipcommit.Config{
		BucketCount: testBuckets,
		Faults:      controller,
	})
	if err != nil {
		t.Fatalf("Open(%s): %v", root, err)
	}
	t.Cleanup(func() { _ = engine.Close() })
	return engine
}

func openEngineNoCleanup(t *testing.T, root string, controller *flipcommit.FaultController) *flipcommit.Engine {
	t.Helper()
	engine, err := flipcommit.Open(root, flipcommit.Config{
		BucketCount: testBuckets,
		Faults:      controller,
	})
	if err != nil {
		t.Fatalf("Open(%s): %v", root, err)
	}
	return engine
}

func mustMerge(t *testing.T, engine *flipcommit.Engine, request flipcommit.MergeRequest) *flipcommit.MergeResult {
	t.Helper()
	result, err := engine.Merge(context.Background(), request)
	if err != nil {
		t.Fatalf("Merge failed: %v", err)
	}
	return result
}

// seedRoot installs the deterministic v1 seed manifest in root and closes
// the engine so external processes can take the flock.
func seedRoot(t *testing.T, root string) {
	t.Helper()
	engine := openEngineNoCleanup(t, root, nil)
	mustMerge(t, engine, buildRequest(nil, seedShards(), nil))
	if err := engine.Close(); err != nil {
		t.Fatalf("close seed engine: %v", err)
	}
}

// goldenState builds a clean reference root containing only the seed
// (version 1) or seed plus the canonical merge (version 2).
func goldenState(t *testing.T, merged bool) (root string, manifest flipcommit.Manifest, histogram flipcommit.Histogram) {
	t.Helper()
	root = t.TempDir()
	engine := openEngineNoCleanup(t, root, nil)
	mustMerge(t, engine, buildRequest(nil, seedShards(), nil))
	if merged {
		mustMerge(t, engine, buildRequest(canonicalRetire(), canonicalNewShards(), nil))
	}
	manifest = engine.CurrentManifest()
	histogram = engine.Histogram()
	if err := engine.Close(); err != nil {
		t.Fatalf("close golden engine: %v", err)
	}
	return root, manifest, histogram
}

// wantVersionForCut maps each injection cut to the committed version that
// recovery must converge to. Cuts at/after the durable commit point leave
// the v2 flip committed; earlier cuts abort the transaction back to v1.
func wantVersionForCut(cut flipcommit.Cut) uint64 {
	switch cut {
	case flipcommit.CutLogCommitted,
		flipcommit.CutPointerFlip,
		flipcommit.CutHistStart,
		flipcommit.CutHistTmpWritten,
		flipcommit.CutHistCommitted,
		flipcommit.CutRetire,
		flipcommit.CutCleanup:
		return 2
	default:
		return 1
	}
}

func fileRelSet(t *testing.T, root string) map[string]bool {
	t.Helper()
	set := make(map[string]bool)
	err := filepath.WalkDir(root, func(path string, entry os.DirEntry, walkErr error) error {
		if walkErr != nil {
			return walkErr
		}
		if entry.IsDir() {
			return nil
		}
		rel, err := filepath.Rel(root, path)
		if err != nil {
			return err
		}
		set[filepath.ToSlash(rel)] = true
		return nil
	})
	if err != nil {
		t.Fatalf("walk %s: %v", root, err)
	}
	return set
}

func withoutRuntimeFiles(set map[string]bool) map[string]bool {
	out := make(map[string]bool, len(set))
	for path := range set {
		base := filepath.Base(path)
		if base == "LOCK" || base == "flip.log" {
			continue
		}
		out[path] = true
	}
	return out
}

// assertConvergedToGolden checks semantic state, artifact bytes/hashes and
// the exact on-disk file set against a clean golden root.
func assertConvergedToGolden(
	t *testing.T,
	faultyRoot string,
	goldenRoot string,
	recovered *flipcommit.Engine,
	wantVersion uint64,
	goldenManifest flipcommit.Manifest,
	goldenHistogram flipcommit.Histogram,
) {
	t.Helper()

	manifest := recovered.CurrentManifest()
	if manifest.Version != wantVersion {
		t.Fatalf("manifest version = %d, want %d", manifest.Version, wantVersion)
	}
	if !reflect.DeepEqual(manifest.Shards, goldenManifest.Shards) {
		t.Fatalf("shard set mismatch\n got: %+v\nwant: %+v", manifest.Shards, goldenManifest.Shards)
	}

	histogram := recovered.Histogram()
	if histogram.Version != wantVersion || !reflect.DeepEqual(histogram.Buckets, goldenHistogram.Buckets) {
		t.Fatalf("histogram = version %d buckets %v; want version %d buckets %v",
			histogram.Version, histogram.Buckets, wantVersion, goldenHistogram.Buckets)
	}

	report, err := recovered.Verify(context.Background())
	if err != nil {
		t.Fatalf("Verify: %v", err)
	}
	if !report.OK {
		t.Fatalf("Verify not OK: drift=%v missing=%v", report.Drift, report.MissingFiles)
	}

	for _, shard := range manifest.Shards {
		got, err := os.ReadFile(filepath.Join(faultyRoot, filepath.FromSlash(shard.Path)))
		if err != nil {
			t.Fatalf("read recovered artifact %s: %v", shard.Path, err)
		}
		want, err := os.ReadFile(filepath.Join(goldenRoot, filepath.FromSlash(shard.Path)))
		if err != nil {
			t.Fatalf("read golden artifact %s: %v", shard.Path, err)
		}
		if !bytes.Equal(got, want) {
			t.Fatalf("artifact bytes differ for %s", shard.Path)
		}
		sum := sha256.Sum256(got)
		if digest := hex.EncodeToString(sum[:]); digest != shard.SHA256 {
			t.Fatalf("sha256 mismatch for %s: manifest=%s actual=%s", shard.Path, shard.SHA256, digest)
		}
	}

	gotSet := withoutRuntimeFiles(fileRelSet(t, faultyRoot))
	wantSet := withoutRuntimeFiles(fileRelSet(t, goldenRoot))
	if !reflect.DeepEqual(gotSet, wantSet) {
		t.Fatalf("file set mismatch\n extra: %v\nmissing: %v",
			sortedDiff(gotSet, wantSet), sortedDiff(wantSet, gotSet))
	}

	assertNoOrphans(t, faultyRoot, recovered)
}

func sortedDiff(a, b map[string]bool) []string {
	var diff []string
	for path := range a {
		if !b[path] {
			diff = append(diff, path)
		}
	}
	sort.Strings(diff)
	return diff
}

// assertNoOrphans verifies no temp files, non-empty staging area or
// unreferenced tables/manifest payloads remain.
func assertNoOrphans(t *testing.T, root string, engine *flipcommit.Engine) {
	t.Helper()
	manifest := engine.CurrentManifest()
	live := make(map[string]bool)
	for _, shard := range manifest.Shards {
		live[shard.Path] = true
	}
	entries := fileRelSet(t, root)
	for rel := range entries {
		base := filepath.Base(rel)
		if base == "LOCK" || base == "flip.log" || base == "MANIFEST" || base == "HISTOGRAM" {
			continue
		}
		if filepath.Dir(rel) == "staging" {
			t.Fatalf("staging artifact survived recovery: %s", rel)
		}
		if bytes.Contains([]byte(base), []byte(".tmp")) {
			t.Fatalf("temp file survived recovery: %s", rel)
		}
		if filepath.Dir(rel) == "tables" && !live[filepath.ToSlash(filepath.Join("tables", base))] {
			t.Fatalf("unreferenced table artifact survived: %s", rel)
		}
		if filepath.Dir(rel) == "manifests" && len(base) > len("manifest-0.json") {
			body := strings.TrimPrefix(base, "manifest-")
			body = strings.TrimSuffix(body, ".json")
			if version, err := strconv.ParseUint(body, 10, 64); err == nil && version > manifest.Version {
				t.Fatalf("future manifest payload survived: %s", rel)
			}
		}
	}
}
