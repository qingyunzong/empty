package backupguard

import "fmt"

// Segment is an immutable, sequentially numbered log segment.
type Segment struct {
	Seq      uint64 `json:"seq"`
	PrevHash Hash   `json:"prev_hash"`
	Payload  []byte `json:"payload"`
	Hash     Hash   `json:"hash"`
}

// Verify recomputes and compares the segment's committed hash.
func (s Segment) Verify() error {
	if s.Seq == 0 {
		return fmt.Errorf("%w: segment sequence must be positive", ErrSegmentHashMismatch)
	}
	expected := SegmentHash(s.Seq, s.PrevHash, s.Payload)
	if s.Hash != expected {
		return fmt.Errorf("%w: seq=%d", ErrSegmentHashMismatch, s.Seq)
	}
	return nil
}

// Clone returns a copy with an independently owned payload slice.
func (s Segment) Clone() Segment {
	clone := s
	if s.Payload != nil {
		clone.Payload = append(make([]byte, 0, len(s.Payload)), s.Payload...)
	}
	return clone
}
