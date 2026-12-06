package logstream

import (
	"bytes"
	"compress/gzip"
	"fmt"
	"sort"
	"strings"
	"time"
)

// Chunk is an immutable, sealed chunk registered with the object store.
type Chunk struct {
	ID              string
	ObjectKey       string
	Fingerprint     uint64
	Labels          Labels
	Reason          CutReason
	Start           time.Time
	End             time.Time
	CreatedAt       time.Time
	SealedAt        time.Time
	LineCount       int
	RawBytes        int64
	CompressedBytes int64
}

// ChunkHead is the mutable, time-ordered buffer for one active stream.
//
// Entries are kept sorted by (timestamp, line) so mild out-of-order writes are
// reordered inside the head. A live gzip writer tracks compressed size while
// the head is active; sealing uses the same record codec as historical chunks.
type ChunkHead struct {
	fingerprint uint64
	labels      Labels

	entries  []Entry
	rawBytes int64

	compressedBuffer *bytes.Buffer
	gzipWriter       *gzip.Writer

	createdAt   time.Time
	lastWriteAt time.Time
	closed      bool
}

func newChunkHead(fingerprint uint64, labels Labels, now time.Time) *ChunkHead {
	head := &ChunkHead{
		fingerprint:      fingerprint,
		labels:           labels,
		compressedBuffer: &bytes.Buffer{},
		createdAt:        now,
		lastWriteAt:      now,
	}
	head.gzipWriter = gzip.NewWriter(head.compressedBuffer)
	return head
}

// NewChunkHead creates an empty active chunk head for standalone use. The
// Engine/Stream path normally creates and rotates heads internally.
func NewChunkHead(fingerprint uint64, labels Labels, now time.Time) *ChunkHead {
	return newChunkHead(fingerprint, cloneLabels(labels), now)
}

// Append inserts one normalized entry in canonical chronological order and
// writes its framed record to the incremental gzip stream.
func (h *ChunkHead) Append(entry Entry, now time.Time) error {
	if h.closed {
		return ErrChunkClosed
	}
	entry = entry.normalized()
	if err := writeRecord(h.gzipWriter, entry); err != nil {
		return err
	}
	if err := h.gzipWriter.Flush(); err != nil {
		return err
	}

	h.rawBytes += entry.rawBytes()
	h.lastWriteAt = now
	h.insertSorted(entry)
	return nil
}

func (h *ChunkHead) insertSorted(entry Entry) {
	pos := sort.Search(len(h.entries), func(i int) bool {
		return compareEntries(h.entries[i], entry) > 0
	})
	h.entries = append(h.entries, Entry{})
	copy(h.entries[pos+1:], h.entries[pos:])
	h.entries[pos] = entry
}

// Entries returns a sorted copy of the buffered records.
func (h *ChunkHead) Entries() []Entry {
	out := make([]Entry, len(h.entries))
	copy(out, h.entries)
	return out
}

// Len returns the number of buffered lines.
func (h *ChunkHead) Len() int {
	return len(h.entries)
}

// Stats returns current time range and byte/line accounting.
func (h *ChunkHead) Stats() ChunkStats {
	stats := ChunkStats{
		LineCount:       len(h.entries),
		RawBytes:        h.rawBytes,
		CompressedBytes: int64(h.compressedBuffer.Len()),
	}
	if len(h.entries) > 0 {
		stats.Start = h.entries[0].Timestamp
		stats.End = h.entries[len(h.entries)-1].Timestamp
		stats.Span = stats.End.Sub(stats.Start)
	}
	return stats
}

// Due reports whether any automatic cut condition is satisfied.
// Size has priority, followed by event-time span and then idle wall time.
func (h *ChunkHead) Due(now time.Time, cfg Config) (CutReason, bool) {
	stats := h.Stats()
	if cfg.MaxChunkCompressedBytes > 0 &&
		stats.CompressedBytes >= cfg.MaxChunkCompressedBytes {
		return CutSize, true
	}
	if cfg.MaxChunkAge > 0 && stats.Span >= cfg.MaxChunkAge {
		return CutMaxAge, true
	}
	if cfg.ChunkIdlePeriod > 0 && !h.lastWriteAt.IsZero() &&
		now.Sub(h.lastWriteAt) >= cfg.ChunkIdlePeriod {
		return CutIdle, true
	}
	return "", false
}

// Seal finalizes the incremental gzip stream and returns its exact payload.
// The head remains readable through Entries/Stats after sealing.
func (h *ChunkHead) Seal() ([]byte, ChunkStats, error) {
	if h.closed {
		return nil, ChunkStats{}, ErrChunkClosed
	}
	if err := h.gzipWriter.Close(); err != nil {
		return nil, ChunkStats{}, err
	}
	h.closed = true
	stats := h.Stats()
	payload := append([]byte(nil), h.compressedBuffer.Bytes()...)
	return payload, stats, nil
}

func (h *ChunkHead) discardCompressor() {
	if h.gzipWriter != nil {
		_ = h.gzipWriter.Close()
	}
	h.closed = true
}

func compareEntries(left, right Entry) int {
	if comparison := left.Timestamp.Compare(right.Timestamp); comparison != 0 {
		return comparison
	}
	return strings.Compare(left.Line, right.Line)
}

func chunkObjectKey(fingerprint uint64, sequence int, now time.Time) string {
	return fmt.Sprintf("streams/%016x/chunks/%06d-%d.gz", fingerprint, sequence, now.UnixNano())
}

func newChunkFromHead(head *ChunkHead, reason CutReason, sealedAt time.Time, sequence int) (*Chunk, []byte, error) {
	entries := head.Entries()
	payload, err := encodeChunkEntries(entries)
	if err != nil {
		return nil, nil, err
	}
	stats := head.Stats()
	chunk := &Chunk{
		ID:              fmt.Sprintf("%016x-%06d-%d", head.fingerprint, sequence, sealedAt.UnixNano()),
		ObjectKey:       chunkObjectKey(head.fingerprint, sequence, sealedAt),
		Fingerprint:     head.fingerprint,
		Labels:          cloneLabels(head.labels),
		Reason:          reason,
		Start:           stats.Start,
		End:             stats.End,
		CreatedAt:       head.createdAt,
		SealedAt:        sealedAt,
		LineCount:       stats.LineCount,
		RawBytes:        stats.RawBytes,
		CompressedBytes: int64(len(payload)),
	}
	return chunk, payload, nil
}
