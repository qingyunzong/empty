package backupguard

import (
	"context"
	"fmt"
	"time"
)

// Checkpoint is the durable resume anchor for a backup cursor.
//
// NextSeq is the first sequence that has not yet been confirmed. LastSeq and
// LastHash identify the contiguous segment whose hash chain has already been
// verified and copied to the sink.
type Checkpoint struct {
	NextSeq   uint64    `json:"next_seq"`
	LastSeq   uint64    `json:"last_seq"`
	LastHash  Hash      `json:"last_hash"`
	UpdatedAt time.Time `json:"updated_at,omitempty"`
}

// InitialCheckpoint returns the genesis anchor: sequence 1 is next and there
// is no previous segment hash.
func InitialCheckpoint() Checkpoint {
	return Checkpoint{NextSeq: 1}
}

// Validate checks the internal contiguous-sequence and anchor invariants.
func (c Checkpoint) Validate() error {
	if c.NextSeq == 0 {
		return invalidCheckpoint("next_seq must be positive")
	}
	if c.LastSeq == 0 {
		if c.NextSeq != 1 || !c.LastHash.IsZero() {
			return invalidCheckpoint("genesis checkpoint must start at seq 1 with zero hash")
		}
		return nil
	}
	if c.NextSeq != c.LastSeq+1 {
		return invalidCheckpoint("next_seq must equal last_seq+1")
	}
	if c.LastHash.IsZero() {
		return invalidCheckpoint("non-genesis checkpoint requires a last hash")
	}
	return nil
}

// After verifies segment against this checkpoint and returns the checkpoint
// that confirms exactly that segment.
func (c Checkpoint) After(segment Segment) (Checkpoint, error) {
	if err := c.Validate(); err != nil {
		return Checkpoint{}, err
	}
	if err := segment.Verify(); err != nil {
		return Checkpoint{}, err
	}
	if segment.Seq != c.NextSeq {
		return Checkpoint{}, fmt.Errorf("%w: expected seq %d, got %d", ErrCheckpointGap, c.NextSeq, segment.Seq)
	}
	if segment.PrevHash != c.LastHash {
		return Checkpoint{}, fmt.Errorf("%w: segment %d", ErrAnchorMismatch, segment.Seq)
	}
	next := Checkpoint{
		NextSeq:   segment.Seq + 1,
		LastSeq:   segment.Seq,
		LastHash:  segment.Hash,
		UpdatedAt: time.Now().UTC(),
	}
	if err := next.Validate(); err != nil {
		return Checkpoint{}, err
	}
	return next, nil
}

func invalidCheckpoint(message string) error {
	return &CheckpointError{Message: message}
}

// CheckpointError describes an invalid checkpoint record.
type CheckpointError struct {
	Message string
}

func (e *CheckpointError) Error() string {
	return ErrInvalidCheckpoint.Error() + ": " + e.Message
}

func (e *CheckpointError) Unwrap() error {
	return ErrInvalidCheckpoint
}

// CheckpointStore persists checkpoints across reconnects and process restarts.
type CheckpointStore interface {
	LoadCheckpoint(ctx context.Context, id CursorID) (Checkpoint, error)
	SaveCheckpoint(ctx context.Context, id CursorID, checkpoint Checkpoint) error
}
