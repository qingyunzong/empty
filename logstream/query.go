package logstream

import (
	"container/heap"
	"fmt"
	"sort"
	"strings"
	"time"
)

// LabelMatcher is an exact label equality filter.
type LabelMatcher struct {
	Name  string
	Value string
}

// Matches reports whether the label set contains the required key/value.
func (m LabelMatcher) Matches(labels Labels) bool {
	return labels[m.Name] == m.Value
}

// QueryOptions configures a multi-stream merge query.
//
// Time bounds are inclusive. A zero Start/End means unbounded on that side.
// Limit <= 0 means no limit. Offset skips deduplicated output records.
// Deduplication is enabled unless DisableDedupe is true.
type QueryOptions struct {
	Matchers      []LabelMatcher
	Selector      func(Labels) bool
	Direction     Direction
	Start         time.Time
	End           time.Time
	Limit         int
	Offset        int
	DisableDedupe bool
}

func (o QueryOptions) validate() error {
	if !o.Direction.valid() {
		return fmt.Errorf("%w: direction=%d", ErrUnknownDirection, o.Direction)
	}
	if !o.Start.IsZero() && !o.End.IsZero() && o.Start.After(o.End) {
		return fmt.Errorf("%w: start %s is after end %s",
			ErrInvalidConfig, o.Start.Format(time.RFC3339Nano), o.End.Format(time.RFC3339Nano))
	}
	if o.Limit < 0 || o.Offset < 0 {
		return fmt.Errorf("%w: limit and offset must be non-negative", ErrInvalidConfig)
	}
	return nil
}

func (o QueryOptions) matchesLabels(labels Labels) bool {
	for _, matcher := range o.Matchers {
		if !matcher.Matches(labels) {
			return false
		}
	}
	if o.Selector != nil && !o.Selector(cloneLabels(labels)) {
		return false
	}
	return true
}

// Query merges every stream selected by Matchers/Selector. With no matchers
// and no selector it queries all known streams.
func (e *Engine) Query(options QueryOptions) (*MergeIterator, error) {
	if err := options.validate(); err != nil {
		return nil, err
	}
	return e.buildMergeIterator(e.matchingStreams(options), options)
}

// QueryLabels queries the single stream whose canonical fingerprint matches
// labels. An unknown label set yields an empty iterator rather than an error.
func (e *Engine) QueryLabels(labels Labels, options QueryOptions) (*MergeIterator, error) {
	if err := options.validate(); err != nil {
		return nil, err
	}
	stream, err := e.StreamByFingerprint(FingerprintLabels(labels))
	if err != nil {
		return newMergeIterator(nil, options), nil
	}
	return e.buildMergeIterator([]*Stream{stream}, options)
}

// QueryFingerprints queries the existing streams with the given fingerprints.
// Unknown fingerprints are ignored.
func (e *Engine) QueryFingerprints(fingerprints []uint64, options QueryOptions) (*MergeIterator, error) {
	if err := options.validate(); err != nil {
		return nil, err
	}
	streams := make([]*Stream, 0, len(fingerprints))
	for _, fingerprint := range fingerprints {
		stream, err := e.StreamByFingerprint(fingerprint)
		if err == nil {
			streams = append(streams, stream)
		}
	}
	return e.buildMergeIterator(streams, options)
}

func (e *Engine) buildMergeIterator(streams []*Stream, options QueryOptions) (*MergeIterator, error) {
	items := make([]*heapItem, 0)

	for _, stream := range streams {
		stream.mu.Lock()
		fingerprint := stream.fingerprint
		headEntries := stream.head.Entries()
		chunks := append([]*Chunk(nil), stream.chunks...)
		store := e.cfg.ObjectStore
		stream.mu.Unlock()

		if len(headEntries) > 0 {
			cursor := newSegmentCursor(
				fmt.Sprintf("head-%016x", fingerprint), fingerprint, headEntries, options)
			if cursor.HasCurrent() {
				items = append(items, &heapItem{cursor: cursor})
			}
		}

		for _, chunk := range chunks {
			payload, err := store.GetObject(chunk.ObjectKey)
			if err != nil {
				return nil, fmt.Errorf("load chunk %s: %w", chunk.ID, err)
			}
			entries, err := decodeChunkEntries(payload)
			if err != nil {
				return nil, fmt.Errorf("decode chunk %s: %w", chunk.ID, err)
			}
			cursor := newSegmentCursor(chunk.ID, chunk.Fingerprint, entries, options)
			if cursor.HasCurrent() {
				items = append(items, &heapItem{cursor: cursor})
			}
		}
	}

	return newMergeIterator(items, options), nil
}

// MergeIterator is a streaming k-way merge over active heads and immutable
// chunks. It implements the standard Next/Entry iteration pattern.
type MergeIterator struct {
	heap    *mergeHeap
	options QueryOptions
	seen    map[dedupeKey]struct{}
	skipped int
	emitted int
	current Entry
	closed  bool
}

type dedupeKey struct {
	fingerprint uint64
	timestamp   int64
	line        string
}

// newMergeIterator creates a merge iterator from internal segment heap items.
func newMergeIterator(items []*heapItem, options QueryOptions) *MergeIterator {
	heapItems := make(mergeHeap, 0, len(items))
	for _, item := range items {
		if item != nil && item.cursor != nil {
			heapItems = append(heapItems, item)
		}
	}
	iterator := &MergeIterator{
		heap:    &heapItems,
		options: options,
		seen:    make(map[dedupeKey]struct{}),
	}
	heap.Init(iterator.heap)
	return iterator
}

// Next advances to the next deduplicated, offset/limit-filtered entry.
func (it *MergeIterator) Next() bool {
	if it.closed {
		return false
	}
	if it.options.Limit > 0 && it.emitted >= it.options.Limit {
		it.closed = true
		return false
	}

	for it.heap.Len() > 0 {
		item := heap.Pop(it.heap).(*heapItem)
		entry := item.cursor.Current()

		// Advance the segment immediately and retain its next candidate in the
		// heap before deciding whether the popped record is emitted.
		item.cursor.Advance()
		if item.cursor.HasCurrent() {
			heap.Push(it.heap, item)
		}

		key := dedupeKey{
			fingerprint: item.cursor.fingerprint,
			timestamp:   entry.Timestamp.UnixNano(),
			line:        entry.Line,
		}
		if !it.options.DisableDedupe {
			if _, duplicate := it.seen[key]; duplicate {
				continue
			}
			it.seen[key] = struct{}{}
		}

		if it.options.Offset > 0 && it.skipped < it.options.Offset {
			it.skipped++
			continue
		}

		it.current = entry
		it.emitted++
		return true
	}

	it.closed = true
	return false
}

// Entry returns the entry most recently returned by Next.
func (it *MergeIterator) Entry() Entry { return it.current }

// Err always returns nil for the in-memory implementation; decoding and
// storage errors are returned by Query construction.
func (it *MergeIterator) Err() error { return nil }

// Close releases iterator state. The current implementation has no open files.
func (it *MergeIterator) Close() error {
	it.closed = true
	return nil
}

// Collect drains an iterator into a slice and closes it.
func Collect(iterator *MergeIterator) ([]Entry, error) {
	defer func() { _ = iterator.Close() }()
	entries := make([]Entry, 0)
	for iterator.Next() {
		entries = append(entries, iterator.Entry())
	}
	return entries, iterator.Err()
}

type segmentCursor struct {
	id          string
	fingerprint uint64
	direction   Direction
	entries     []Entry
	position    int
}

func newSegmentCursor(id string, fingerprint uint64, entries []Entry, options QueryOptions) *segmentCursor {
	filtered := make([]Entry, 0, len(entries))
	for _, entry := range entries {
		if entry.Timestamp.Before(options.Start) && !options.Start.IsZero() {
			continue
		}
		if entry.Timestamp.After(options.End) && !options.End.IsZero() {
			continue
		}
		filtered = append(filtered, entry)
	}
	sort.SliceStable(filtered, func(i, j int) bool {
		return compareEntries(filtered[i], filtered[j]) < 0
	})

	position := 0
	if options.Direction == Backward {
		position = len(filtered) - 1
	}
	return &segmentCursor{
		id:          id,
		fingerprint: fingerprint,
		direction:   options.Direction,
		entries:     filtered,
		position:    position,
	}
}

func (c *segmentCursor) Current() Entry {
	if c.position < 0 || c.position >= len(c.entries) {
		return Entry{}
	}
	return c.entries[c.position]
}

func (c *segmentCursor) HasCurrent() bool {
	return c.position >= 0 && c.position < len(c.entries)
}

func (c *segmentCursor) Advance() {
	if c.direction == Forward {
		c.position++
	} else {
		c.position--
	}
}

type heapItem struct {
	cursor *segmentCursor
	index  int
}

type mergeHeap []*heapItem

func (h mergeHeap) Len() int { return len(h) }

func (h mergeHeap) Less(i, j int) bool {
	return mergeCompare(h[i].cursor, h[j].cursor) < 0
}

func (h mergeHeap) Swap(i, j int) {
	h[i], h[j] = h[j], h[i]
	h[i].index = i
	h[j].index = j
}

func (h *mergeHeap) Push(value any) {
	item := value.(*heapItem)
	item.index = len(*h)
	*h = append(*h, item)
}

func (h *mergeHeap) Pop() any {
	old := *h
	length := len(old)
	item := old[length-1]
	old[length-1] = nil
	*h = old[:length-1]
	return item
}

func mergeCompare(left, right *segmentCursor) int {
	leftEntry := left.Current()
	rightEntry := right.Current()

	comparison := compareEntries(leftEntry, rightEntry)
	if left.direction == Backward {
		comparison = -comparison
	}
	if comparison != 0 {
		return comparison
	}

	// Identical timestamp and line can still belong to different streams.
	// Fingerprint gives a total, deterministic heap tie order. For backward,
	// reverse that tie as well so iteration is the exact reverse of forward.
	if left.direction == Forward {
		switch {
		case left.fingerprint < right.fingerprint:
			return -1
		case left.fingerprint > right.fingerprint:
			return 1
		default:
			return strings.Compare(left.id, right.id)
		}
	}
	switch {
	case left.fingerprint > right.fingerprint:
		return -1
	case left.fingerprint < right.fingerprint:
		return 1
	default:
		return -strings.Compare(left.id, right.id)
	}
}
