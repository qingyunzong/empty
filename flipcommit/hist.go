package flipcommit

import (
	"encoding/json"
	"fmt"
	"os"
)

// expectedHistogram derives the authoritative global distribution from the
// full manifest: every live shard contributes its per-bucket key points.
// The manifest is the source of truth; the histogram is an incremental
// cache that reconciliation can always rebuild.
func expectedHistogram(manifest *Manifest, buckets int) ([]uint64, error) {
	expected := make([]uint64, buckets)
	for _, shard := range manifest.Shards {
		if len(shard.Counts) != buckets {
			return nil, fmt.Errorf("%w: shard %q has %d bucket counts, configured %d",
				ErrInconsistent, shard.Name, len(shard.Counts), buckets)
		}
		addInto(expected, shard.Counts)
	}
	return expected, nil
}

// applyDelta applies a signed increment to a histogram vector. A negative
// resulting count means the delta chain is invalid and the caller must
// rebuild from the manifest.
func applyDelta(base []uint64, delta []int64) ([]uint64, error) {
	if len(base) != len(delta) {
		return nil, fmt.Errorf("delta length %d does not match histogram %d", len(delta), len(base))
	}
	out := make([]uint64, len(base))
	for i := range base {
		value := int64(base[i]) + delta[i]
		if value < 0 {
			return nil, fmt.Errorf("bucket %d would become negative (%d + %d)", i, base[i], delta[i])
		}
		out[i] = uint64(value)
	}
	return out, nil
}

func (e *Engine) loadHistogram() (*Histogram, error) {
	data, err := os.ReadFile(e.histPath())
	if err != nil {
		if os.IsNotExist(err) {
			return &Histogram{Version: 0, Buckets: make([]uint64, e.buckets)}, nil
		}
		return nil, err
	}
	var histogram Histogram
	if err := json.Unmarshal(data, &histogram); err != nil {
		return nil, fmt.Errorf("%w: parse %s: %v", ErrInconsistent, e.histPath(), err)
	}
	if len(histogram.Buckets) != e.buckets {
		return nil, fmt.Errorf("%w: histogram has %d buckets, configured %d",
			ErrInconsistent, len(histogram.Buckets), e.buckets)
	}
	return &histogram, nil
}

// publishHistogramLocked atomically writes the histogram snapshot. The
// named cuts around temp-file write/rename model a mid-update power loss.
// Caller holds e.mu.
func (e *Engine) publishHistogramLocked(version uint64, buckets []uint64) error {
	if err := e.faults.Cut(CutHistStart); err != nil {
		return err
	}
	data, err := marshalIndent(&Histogram{Version: version, Buckets: buckets})
	if err != nil {
		return err
	}
	dir := e.rootPath(dirHist)
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return err
	}
	tmp, err := os.CreateTemp(dir, "."+fileHistPointer+".tmp-*")
	if err != nil {
		return err
	}
	tmpName := tmp.Name()
	if _, err := tmp.Write(data); err != nil {
		_ = tmp.Close()
		_ = os.Remove(tmpName)
		return err
	}
	if err := tmp.Sync(); err != nil {
		_ = tmp.Close()
		_ = os.Remove(tmpName)
		return err
	}
	if err := tmp.Close(); err != nil {
		_ = os.Remove(tmpName)
		return err
	}
	if err := e.faults.Cut(CutHistTmpWritten); err != nil {
		// The temp file is intentionally left behind so recovery cleanup
		// can reap it; a simulated crash tears down the engine handles.
		return err
	}
	if err := os.Rename(tmpName, e.histPath()); err != nil {
		_ = os.Remove(tmpName)
		return err
	}
	if err := syncDir(dir); err != nil {
		return err
	}
	return e.faults.Cut(CutHistCommitted)
}

type histAdvance struct {
	from    uint64
	rebuilt bool
	drift   []int64
}

// advanceHistogramLocked brings the persisted histogram to the latest
// committed manifest. It first replays incremental deltas for every commit
// newer than the persisted histogram version (so a crash between manifest
// flip and histogram apply is caught up exactly once via versioning), then
// reconciles the result against the manifest-derived totals. Any drift,
// corrupt snapshot or broken delta chain triggers an authoritative rebuild.
// Caller holds e.mu.
func (e *Engine) advanceHistogramLocked(commits []CommitRecord) (histAdvance, error) {
	advance := histAdvance{}
	if len(commits) == 0 {
		current, err := e.loadHistogram()
		if err != nil {
			if rebuildErr := e.publishHistogramLocked(0, make([]uint64, e.buckets)); rebuildErr != nil {
				return advance, rebuildErr
			}
			e.hist = &Histogram{Version: 0, Buckets: make([]uint64, e.buckets)}
			advance.rebuilt = true
			return advance, nil
		}
		e.hist = current
		return advance, nil
	}

	latest := commits[len(commits)-1]
	expected, err := expectedHistogram(&latest.Manifest, e.buckets)
	if err != nil {
		return advance, err
	}

	current, loadErr := e.loadHistogram()
	if loadErr != nil {
		if err := e.publishHistogramLocked(latest.Version, expected); err != nil {
			return advance, err
		}
		e.hist = &Histogram{Version: latest.Version, Buckets: cloneU64(expected)}
		advance.from = 0
		advance.rebuilt = true
		return advance, nil
	}
	advance.from = current.Version

	working := cloneU64(current.Buckets)
	for _, rec := range commits {
		if rec.Version <= current.Version {
			continue
		}
		next, deltaErr := applyDelta(working, rec.HistDelta)
		if deltaErr != nil {
			if err := e.publishHistogramLocked(latest.Version, expected); err != nil {
				return advance, err
			}
			e.hist = &Histogram{Version: latest.Version, Buckets: cloneU64(expected)}
			advance.rebuilt = true
			return advance, nil
		}
		working = next
	}

	if !equalU64(working, expected) {
		advance.drift = signedDiff(working, expected)
		if err := e.publishHistogramLocked(latest.Version, expected); err != nil {
			return advance, err
		}
		e.hist = &Histogram{Version: latest.Version, Buckets: cloneU64(expected)}
		advance.rebuilt = true
		return advance, nil
	}

	if current.Version != latest.Version {
		if err := e.publishHistogramLocked(latest.Version, working); err != nil {
			return advance, err
		}
		e.hist = &Histogram{Version: latest.Version, Buckets: cloneU64(working)}
	} else {
		e.hist = current
	}
	return advance, nil
}
