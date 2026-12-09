package flipcommit

import "time"

// Shard is one live table/shard file referenced by a Manifest. Path is
// root-relative with slash separators (for example "tables/shard-7.sst").
// MinKey/MaxKey are hex-encoded inclusive key boundaries used by the range
// scheduler; Counts holds the key-point count per configured histogram
// bucket and is the distribution source of truth for reconciliation.
type Shard struct {
	Name   string   `json:"name"`
	Path   string   `json:"path"`
	MinKey string   `json:"min_key,omitempty"`
	MaxKey string   `json:"max_key,omitempty"`
	Size   int64    `json:"size"`
	SHA256 string   `json:"sha256,omitempty"`
	Counts []uint64 `json:"counts"`
}

// Manifest is the complete versioned file list after a merge. Every flip
// commit embeds the full manifest, so the log is self-contained and the
// manifest is always reconstructable.
type Manifest struct {
	Version   uint64    `json:"version"`
	CreatedAt time.Time `json:"created_at"`
	Shards    []Shard   `json:"shards"`
}

// Histogram is the global key-range distribution snapshot. Version tracks
// the manifest version it has been reconciled to.
type Histogram struct {
	Version uint64   `json:"version"`
	Buckets []uint64 `json:"buckets"`
}

// Pointer is the atomic MANIFEST pointer file content.
type Pointer struct {
	Version  uint64 `json:"version"`
	Manifest string `json:"manifest"`
	SHA256   string `json:"sha256"`
}

// CommitRecord is the single atomic flip-log record. It carries both the
// manifest flip and the histogram increment, making the dual commit
// recoverable from one durable record.
type CommitRecord struct {
	Kind        string    `json:"kind"`
	TxnID       string    `json:"txn_id"`
	Version     uint64    `json:"version"`
	CommittedAt time.Time `json:"committed_at"`
	Manifest    Manifest  `json:"manifest"`
	// HistDelta is the signed per-bucket change relative to the previous
	// committed global distribution.
	HistDelta []int64 `json:"hist_delta"`
	// HistAfter is the authoritative full distribution after the commit.
	HistAfter []uint64 `json:"hist_after"`
	// Retire lists root-relative old table paths replaced by this merge.
	Retire []string `json:"retire"`
}

// ShardSpec describes one new shard produced by a MergeRequest.Build
// callback. File is the basename of the artifact inside the staging
// directory; the engine hashes, fsyncs and renames it into tables/.
type ShardSpec struct {
	Name   string
	File   string
	MinKey []byte
	MaxKey []byte
	Counts []uint64
}

// MergeRequest is one compaction/merge transaction. Retire names the
// current manifest paths replaced by the Build outputs. Build writes the
// new shard artifacts into the provided staging directory.
type MergeRequest struct {
	Retire []string
	Build  func(stagingDir string) ([]ShardSpec, error)
}

// MergeResult is returned after a fully finalized merge.
type MergeResult struct {
	TxnID     string
	Version   uint64
	Manifest  Manifest
	Histogram Histogram
}

// Config configures an Engine.
type Config struct {
	// BucketCount is the fixed number of histogram buckets; every shard
	// Counts vector must have this length. Defaults to 16.
	BucketCount int
	// Faults optionally arms cut-point injection.
	Faults *FaultController
	// Quarantine moves orphan artifacts under root/trash instead of
	// deleting them during cleanup.
	Quarantine bool
}

func (c Config) normalized() Config {
	if c.BucketCount <= 0 {
		c.BucketCount = 16
	}
	return c
}

// CleanupReport enumerates the half-finished artifacts reaped by a sweep.
type CleanupReport struct {
	RemovedStagingDirs     []string `json:"removed_staging_dirs"`
	RemovedTempFiles       []string `json:"removed_temp_files"`
	RemovedOrphanManifests []string `json:"removed_orphan_manifests"`
	RemovedOrphanTables    []string `json:"removed_orphan_tables"`
	Quarantined            []string `json:"quarantined"`
}

// ReconcileReport describes a recovery/reconciliation pass.
type ReconcileReport struct {
	ReplayedCommits       int           `json:"replayed_commits"`
	TornTailBytes         int64         `json:"torn_tail_bytes"`
	TornTailTruncated     bool          `json:"torn_tail_truncated"`
	PointerFixed          bool          `json:"pointer_fixed"`
	ManifestFileRewritten bool          `json:"manifest_file_rewritten"`
	HistCaughtFrom        uint64        `json:"hist_caught_from"`
	HistRebuilt           bool          `json:"hist_rebuilt"`
	HistDrift             []int64       `json:"hist_drift,omitempty"`
	Cleanup               CleanupReport `json:"cleanup"`
	FinalVersion          uint64        `json:"final_version"`
}

// VerifyReport is the post-reconciliation consistency verdict.
type VerifyReport struct {
	OK               bool     `json:"ok"`
	ManifestVersion  uint64   `json:"manifest_version"`
	HistogramVersion uint64   `json:"histogram_version"`
	Expected         []uint64 `json:"expected"`
	Actual           []uint64 `json:"actual"`
	Drift            []int64  `json:"drift"`
	MissingFiles     []string `json:"missing_files"`
}
