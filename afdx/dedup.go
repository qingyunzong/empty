package afdx

import (
	"fmt"
	"sync"
	"unsafe"
)

// SequencePolicy selects the sequence-state interpretation used by a decoder.
type SequencePolicy uint8

const (
	// SequenceAFDX implements ARINC 664 semantics: SN=0 is a reset marker
	// and normal sequence numbers are 1..255 with legal wrap 255 -> 1.
	SequenceAFDX SequencePolicy = iota
	// SequenceMod256 implements a plain 0..255 modulo-256 counter.
	SequenceMod256
	// SequenceAny disables wrap rejection and only reports transitions.
	SequenceAny
)

// Valid reports whether the policy is supported.
func (p SequencePolicy) Valid() bool {
	return p == SequenceAFDX || p == SequenceMod256 || p == SequenceAny
}

// String returns the policy name.
func (p SequencePolicy) String() string {
	switch p {
	case SequenceAFDX:
		return "afdx"
	case SequenceMod256:
		return "mod256"
	case SequenceAny:
		return "any"
	default:
		return fmt.Sprintf("unknown(%d)", byte(p))
	}
}

// SequenceStatus describes the observed sequence transition.
type SequenceStatus uint8

const (
	SequenceDuplicate SequenceStatus = iota
	SequenceInitial
	SequenceOK
	SequenceWrapped
	SequenceReset
	SequenceGap
	SequenceIllegalWrap
)

// String returns a stable status name.
func (s SequenceStatus) String() string {
	switch s {
	case SequenceDuplicate:
		return "duplicate"
	case SequenceInitial:
		return "initial"
	case SequenceOK:
		return "ok"
	case SequenceWrapped:
		return "wrapped"
	case SequenceReset:
		return "reset"
	case SequenceGap:
		return "gap"
	case SequenceIllegalWrap:
		return "illegal_wrap"
	default:
		return fmt.Sprintf("unknown(%d)", byte(s))
	}
}

// SequenceResult is the wrap-aware sequence classification for one new copy.
type SequenceResult struct {
	Status   SequenceStatus
	Policy   SequencePolicy
	Previous uint8
	Current  uint8
	Expected uint8
	Gap      int
	Valid    bool
	Message  string
}

// DedupReason explains a redundancy decision.
type DedupReason uint8

const (
	DedupNew DedupReason = iota
	DedupDuplicate
)

// String returns the dedup reason name.
func (r DedupReason) String() string {
	switch r {
	case DedupNew:
		return "new"
	case DedupDuplicate:
		return "duplicate"
	default:
		return fmt.Sprintf("unknown(%d)", byte(r))
	}
}

// DedupDecision is the result of dual-network redundancy filtering.
type DedupDecision struct {
	Accepted   bool
	Reason     DedupReason
	VLID       uint16
	Sequence   uint8
	Channel    Channel
	WindowSize int
}

// vlMeta is the fixed-size per-VL state. The ring itself is stored in one
// flat byte slice so adding VLs never creates map growth or per-VL allocations.
type vlMeta struct {
	Head  uint16
	Count uint16
	Last  uint8
	Flags uint8
}

const (
	vlMetaInitialized byte = 1 << iota
	vlMetaLastReset
)

// Deduper performs bounded VL-keyed sequence deduplication. It is safe for
// concurrent use by separate network decoders sharing one redundancy view.
type Deduper struct {
	mu         sync.Mutex
	windowSize int
	maxVLID    uint16
	policy     SequencePolicy
	rings      []byte
	meta       []vlMeta
}

// NewDeduper creates a deduplication table for VL IDs 0..maxVLID and a ring
// window of windowSize recent sequence numbers per VL. windowSize must be
// between 1 and 256. The retained table size is fixed and does not grow with
// traffic volume.
func NewDeduper(windowSize int, maxVLID uint16) (*Deduper, error) {
	if windowSize < 1 || windowSize > 256 {
		return nil, fmt.Errorf("%w: dedup window must be in [1,256], got %d",
			ErrInvalidConfig, windowSize)
	}
	tableSize := int(maxVLID) + 1
	return &Deduper{
		windowSize: windowSize,
		maxVLID:    maxVLID,
		policy:     SequenceAFDX,
		rings:      make([]byte, tableSize*windowSize),
		meta:       make([]vlMeta, tableSize),
	}, nil
}

// NewDeduperWithPolicy is NewDeduper with an explicit sequence policy.
func NewDeduperWithPolicy(windowSize int, maxVLID uint16, policy SequencePolicy) (*Deduper, error) {
	if !policy.Valid() {
		return nil, fmt.Errorf("%w: unknown sequence policy %d", ErrInvalidConfig, byte(policy))
	}
	d, err := NewDeduper(windowSize, maxVLID)
	if err != nil {
		return nil, err
	}
	d.policy = policy
	return d, nil
}

// WindowSize returns the configured ring capacity.
func (d *Deduper) WindowSize() int { return d.windowSize }

// MaxVLID returns the largest supported VL identifier.
func (d *Deduper) MaxVLID() uint16 { return d.maxVLID }

// SetPolicy changes the sequence interpretation.
func (d *Deduper) SetPolicy(policy SequencePolicy) {
	d.mu.Lock()
	defer d.mu.Unlock()
	if policy.Valid() {
		d.policy = policy
	}
}

// MemoryUsage returns the persistent byte count owned by the dedup table.
func (d *Deduper) MemoryUsage() int {
	d.mu.Lock()
	defer d.mu.Unlock()
	return len(d.rings) + len(d.meta)*int(unsafe.Sizeof(vlMeta{}))
}

// Reset clears all dedup and sequence state without releasing the fixed
// backing arrays.
func (d *Deduper) Reset() {
	d.mu.Lock()
	defer d.mu.Unlock()
	clear(d.rings)
	clear(d.meta)
}

// Check reports whether frame is a new redundant copy. Sequence classification
// is discarded; use Accept when sequence state is also needed.
func (d *Deduper) Check(frame *Frame) DedupDecision {
	decision, _ := d.Accept(frame)
	return decision
}

// Accept performs atomically both redundancy lookup and wrap-aware sequence
// observation. Duplicate copies do not advance sequence state.
func (d *Deduper) Accept(frame *Frame) (DedupDecision, SequenceResult) {
	d.mu.Lock()
	defer d.mu.Unlock()

	if frame == nil {
		return DedupDecision{}, SequenceResult{
			Status:  SequenceIllegalWrap,
			Valid:   false,
			Message: "nil frame",
		}
	}
	if int(frame.VLID) >= len(d.meta) {
		return DedupDecision{
			VLID:       frame.VLID,
			Sequence:   frame.Sequence,
			Channel:    frame.Channel,
			WindowSize: d.windowSize,
		}, SequenceResult{
			Status:  SequenceIllegalWrap,
			Current: frame.Sequence,
			Policy:  d.policy,
			Valid:   false,
			Message: "VLID is outside the bounded deduplication table",
		}
	}

	meta := &d.meta[frame.VLID]
	base := int(frame.VLID) * d.windowSize
	duplicate := false
	for i := uint16(0); i < meta.Count; i++ {
		if d.rings[base+int(i)] == frame.Sequence {
			duplicate = true
			break
		}
	}

	decision := DedupDecision{
		VLID:       frame.VLID,
		Sequence:   frame.Sequence,
		Channel:    frame.Channel,
		WindowSize: d.windowSize,
		Accepted:   !duplicate,
	}
	if duplicate {
		decision.Reason = DedupDuplicate
		return decision, SequenceResult{
			Status:  SequenceDuplicate,
			Policy:  d.policy,
			Current: frame.Sequence,
			Valid:   true,
		}
	}

	decision.Reason = DedupNew
	if meta.Count < uint16(d.windowSize) {
		d.rings[base+int(meta.Count)] = frame.Sequence
		meta.Count++
	} else {
		d.rings[base+int(meta.Head)] = frame.Sequence
		meta.Head = (meta.Head + 1) % uint16(d.windowSize)
	}

	result := d.observeSequenceLocked(meta, frame)
	result.Policy = d.policy
	return decision, result
}

func (d *Deduper) observeSequenceLocked(meta *vlMeta, frame *Frame) SequenceResult {
	if meta.Flags&vlMetaInitialized == 0 {
		meta.Flags |= vlMetaInitialized
		meta.Last = frame.Sequence
		if frame.Sequence == 0 && d.policy == SequenceAFDX {
			meta.Flags |= vlMetaLastReset
			return SequenceResult{
				Status:   SequenceReset,
				Current:  0,
				Expected: 1,
				Valid:    true,
				Message:  "AFDX sequence reset marker",
			}
		}
		return SequenceResult{
			Status:  SequenceInitial,
			Current: frame.Sequence,
			Valid:   true,
		}
	}

	previous := meta.Last
	result := SequenceResult{
		Previous: previous,
		Current:  frame.Sequence,
		Valid:    true,
	}

	switch d.policy {
	case SequenceAny:
		result.Status = SequenceOK
		result.Message = "sequence validation disabled"
		meta.Last = frame.Sequence
		return result

	case SequenceMod256:
		expected := byte((int(previous) + 1) % 256)
		result.Expected = expected
		if frame.Sequence == expected {
			if previous == 255 {
				result.Status = SequenceWrapped
				result.Message = "mod-256 wrap 255 -> 0"
			} else {
				result.Status = SequenceOK
			}
		} else {
			result.Status = SequenceGap
			result.Gap = int(frame.Sequence) - int(previous)
			result.Message = fmt.Sprintf("sequence jump %d -> %d", previous, frame.Sequence)
			if previous == 255 {
				result.Status = SequenceIllegalWrap
				result.Valid = false
				result.Message = fmt.Sprintf(
					"mod-256 wrap from 255 must reach 0, got %d", frame.Sequence)
			}
		}
		meta.Last = frame.Sequence
		return result

	default: // SequenceAFDX
		if frame.Sequence == 0 {
			meta.Last = 0
			meta.Flags |= vlMetaLastReset
			result.Status = SequenceReset
			result.Expected = 1
			result.Message = "AFDX sequence reset marker (SN=0)"
			return result
		}

		if meta.Flags&vlMetaLastReset != 0 {
			meta.Flags &^= vlMetaLastReset
			meta.Last = frame.Sequence
			result.Expected = 1
			if frame.Sequence == 1 {
				result.Status = SequenceOK
				result.Message = "first sequence after reset"
			} else {
				result.Status = SequenceGap
				result.Gap = int(frame.Sequence) - 1
				result.Message = fmt.Sprintf("sequence after reset must start at 1, got %d", frame.Sequence)
			}
			return result
		}

		if previous >= 1 && previous <= 254 {
			expected := previous + 1
			result.Expected = expected
			if frame.Sequence == expected {
				result.Status = SequenceOK
			} else {
				result.Status = SequenceGap
				result.Gap = int(frame.Sequence) - int(previous)
				result.Message = fmt.Sprintf("sequence jump %d -> %d", previous, frame.Sequence)
			}
			meta.Last = frame.Sequence
			return result
		}

		if previous == 255 {
			result.Expected = 1
			if frame.Sequence == 1 {
				result.Status = SequenceWrapped
				result.Message = "legal AFDX wrap 255 -> 1"
			} else {
				result.Status = SequenceIllegalWrap
				result.Valid = false
				result.Message = fmt.Sprintf(
					"illegal AFDX wrap state 255 -> %d; legal normal wrap is 255 -> 1 and SN=0 is reset",
					frame.Sequence)
			}
			meta.Last = frame.Sequence
			return result
		}

		meta.Last = frame.Sequence
		result.Status = SequenceInitial
		return result
	}
}
