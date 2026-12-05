package projector

import (
	"sort"
	"sync"
)

// StreamCheckpoint is the serializable compressed dedup state for one stream.
//
// Watermark means every sequence at or below it is durably applied. Words is a
// sparse 64-bit compressed bitmap for sequences above the watermark that were
// applied out of contiguous order.
type StreamCheckpoint struct {
	Watermark uint64            `json:"watermark"`
	Words     map[uint64]uint64 `json:"words,omitempty"`
}

type streamDedup struct {
	watermark uint64
	words     map[uint64]uint64
}

// DedupIndex combines a contiguous watermark with a sparse compressed bitmap.
// It is safe for concurrent use.
type DedupIndex struct {
	mu      sync.RWMutex
	streams map[string]*streamDedup
}

// NewDedupIndex creates an empty deduplication index.
func NewDedupIndex() *DedupIndex {
	return &DedupIndex{streams: make(map[string]*streamDedup)}
}

// Has reports whether ref was already applied or is represented by the
// watermark/bitmap.
func (d *DedupIndex) Has(ref Ref) bool {
	d.mu.RLock()
	defer d.mu.RUnlock()
	stream := d.streams[ref.StreamID]
	if stream == nil {
		return false
	}
	if ref.Seq == 0 {
		return false
	}
	if ref.Seq <= stream.watermark {
		return true
	}
	word, exists := stream.words[ref.Seq>>6]
	if !exists {
		return false
	}
	return word&(uint64(1)<<(ref.Seq&63)) != 0
}

// Mark records an applied reference. It returns false when the reference was
// already present. The contiguous watermark advances through set low bits.
func (d *DedupIndex) Mark(ref Ref) bool {
	if ref.Seq == 0 {
		return false
	}
	d.mu.Lock()
	defer d.mu.Unlock()

	stream := d.ensureStreamLocked(ref.StreamID)
	if ref.Seq <= stream.watermark {
		return false
	}

	wordIndex := ref.Seq >> 6
	bit := uint64(1) << (ref.Seq & 63)
	if stream.words[wordIndex]&bit != 0 {
		return false
	}
	stream.words[wordIndex] |= bit

	for {
		next := stream.watermark + 1
		nextWordIndex := next >> 6
		nextBit := uint64(1) << (next & 63)
		word := stream.words[nextWordIndex]
		if word&nextBit == 0 {
			break
		}
		stream.watermark = next
		word &^= nextBit
		if word == 0 {
			delete(stream.words, nextWordIndex)
		} else {
			stream.words[nextWordIndex] = word
		}
	}
	return true
}

// Watermark returns the contiguous applied watermark for a stream.
func (d *DedupIndex) Watermark(streamID string) uint64 {
	d.mu.RLock()
	defer d.mu.RUnlock()
	stream := d.streams[streamID]
	if stream == nil {
		return 0
	}
	return stream.watermark
}

// Count returns the number of represented applied sequences.
func (d *DedupIndex) Count() uint64 {
	d.mu.RLock()
	defer d.mu.RUnlock()

	var count uint64
	for _, stream := range d.streams {
		count += stream.watermark
		for _, word := range stream.words {
			count += uint64(popcount(word))
		}
	}
	return count
}

// Export returns a serializable deep copy.
func (d *DedupIndex) Export() map[string]StreamCheckpoint {
	d.mu.RLock()
	defer d.mu.RUnlock()

	result := make(map[string]StreamCheckpoint, len(d.streams))
	for streamID, stream := range d.streams {
		checkpoint := StreamCheckpoint{Watermark: stream.watermark}
		if len(stream.words) > 0 {
			checkpoint.Words = make(map[uint64]uint64, len(stream.words))
			for index, word := range stream.words {
				checkpoint.Words[index] = word
			}
		}
		result[streamID] = checkpoint
	}
	return result
}

// Import replaces the index with checkpoint state.
func (d *DedupIndex) Import(checkpoints map[string]StreamCheckpoint) {
	d.mu.Lock()
	defer d.mu.Unlock()

	d.streams = make(map[string]*streamDedup, len(checkpoints))
	for streamID, checkpoint := range checkpoints {
		stream := &streamDedup{watermark: checkpoint.Watermark}
		if len(checkpoint.Words) > 0 {
			stream.words = make(map[uint64]uint64, len(checkpoint.Words))
			for index, word := range checkpoint.Words {
				stream.words[index] = word
			}
		}
		d.streams[streamID] = stream
	}
}

func (d *DedupIndex) ensureStreamLocked(streamID string) *streamDedup {
	stream, exists := d.streams[streamID]
	if !exists {
		stream = &streamDedup{words: make(map[uint64]uint64)}
		d.streams[streamID] = stream
	}
	if stream.words == nil {
		stream.words = make(map[uint64]uint64)
	}
	return stream
}

func popcount(value uint64) int {
	count := 0
	for value != 0 {
		value &= value - 1
		count++
	}
	return count
}

// SortedRefs is a small deterministic helper for tests and diagnostics.
func SortedRefs(refs []Ref) []Ref {
	result := append([]Ref(nil), refs...)
	sort.Slice(result, func(i, j int) bool {
		if result[i].StreamID != result[j].StreamID {
			return result[i].StreamID < result[j].StreamID
		}
		return result[i].Seq < result[j].Seq
	})
	return result
}
