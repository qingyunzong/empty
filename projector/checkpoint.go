package projector

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io/fs"
	"os"
	"path/filepath"
	"sync"
	"time"
)

// ErrCheckpointNotFound indicates that no checkpoint exists yet.
var ErrCheckpointNotFound = errors.New("projector: checkpoint not found")

// Checkpoint is the durable projection position and causal frontier snapshot.
type Checkpoint struct {
	Version      int                         `json:"version"`
	ProjectorID  string                      `json:"projector_id,omitempty"`
	UpdatedAt    time.Time                   `json:"updated_at"`
	AppliedClock VectorClock                 `json:"applied_clock,omitempty"`
	Streams      map[string]StreamCheckpoint `json:"streams"`
}

// CheckpointStore persists projection checkpoints.
type CheckpointStore interface {
	Load(ctx context.Context) (*Checkpoint, error)
	Save(ctx context.Context, checkpoint *Checkpoint) error
}

// MemoryCheckpointStore keeps a checkpoint in process memory.
type MemoryCheckpointStore struct {
	mu         sync.Mutex
	checkpoint *Checkpoint
}

// NewMemoryCheckpointStore creates a memory checkpoint store.
func NewMemoryCheckpointStore() *MemoryCheckpointStore {
	return &MemoryCheckpointStore{}
}

// Load returns the stored checkpoint or ErrCheckpointNotFound.
func (s *MemoryCheckpointStore) Load(context.Context) (*Checkpoint, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.checkpoint == nil {
		return nil, fmt.Errorf("%w", ErrCheckpointNotFound)
	}
	clone := *s.checkpoint
	clone.AppliedClock = s.checkpoint.AppliedClock.Clone()
	clone.Streams = make(map[string]StreamCheckpoint, len(s.checkpoint.Streams))
	for streamID, stream := range s.checkpoint.Streams {
		streamClone := stream
		if stream.Words != nil {
			streamClone.Words = make(map[uint64]uint64, len(stream.Words))
			for index, word := range stream.Words {
				streamClone.Words[index] = word
			}
		}
		clone.Streams[streamID] = streamClone
	}
	return &clone, nil
}

// Save stores a deep copy of the checkpoint.
func (s *MemoryCheckpointStore) Save(_ context.Context, checkpoint *Checkpoint) error {
	if checkpoint == nil {
		return errors.New("projector: nil checkpoint")
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	clone := *checkpoint
	clone.AppliedClock = checkpoint.AppliedClock.Clone()
	clone.Streams = make(map[string]StreamCheckpoint, len(checkpoint.Streams))
	for streamID, stream := range checkpoint.Streams {
		streamClone := stream
		if stream.Words != nil {
			streamClone.Words = make(map[uint64]uint64, len(stream.Words))
			for index, word := range stream.Words {
				streamClone.Words[index] = word
			}
		}
		clone.Streams[streamID] = streamClone
	}
	s.checkpoint = &clone
	return nil
}

// FileCheckpointStore writes JSON checkpoints atomically with fsync and rename.
type FileCheckpointStore struct {
	path string
	mu   sync.Mutex
}

// NewFileCheckpointStore creates the parent directory and a file checkpoint store.
func NewFileCheckpointStore(path string) (*FileCheckpointStore, error) {
	if path == "" {
		return nil, errors.New("projector: checkpoint path is required")
	}
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		return nil, fmt.Errorf("create checkpoint directory: %w", err)
	}
	return &FileCheckpointStore{path: path}, nil
}

// Path returns the checkpoint file path.
func (s *FileCheckpointStore) Path() string {
	return s.path
}

// Load reads and decodes the checkpoint.
func (s *FileCheckpointStore) Load(ctx context.Context) (*Checkpoint, error) {
	if err := ctx.Err(); err != nil {
		return nil, err
	}
	s.mu.Lock()
	defer s.mu.Unlock()

	data, err := os.ReadFile(s.path)
	if errors.Is(err, fs.ErrNotExist) {
		return nil, fmt.Errorf("%w: %s", ErrCheckpointNotFound, s.path)
	}
	if err != nil {
		return nil, fmt.Errorf("read checkpoint: %w", err)
	}

	var checkpoint Checkpoint
	if err := json.Unmarshal(data, &checkpoint); err != nil {
		return nil, fmt.Errorf("decode checkpoint: %w", err)
	}
	if checkpoint.Streams == nil {
		checkpoint.Streams = make(map[string]StreamCheckpoint)
	}
	return &checkpoint, nil
}

// Save atomically replaces the checkpoint file.
func (s *FileCheckpointStore) Save(ctx context.Context, checkpoint *Checkpoint) error {
	if err := ctx.Err(); err != nil {
		return err
	}
	if checkpoint == nil {
		return errors.New("projector: nil checkpoint")
	}

	s.mu.Lock()
	defer s.mu.Unlock()

	data, err := json.MarshalIndent(checkpoint, "", "  ")
	if err != nil {
		return fmt.Errorf("encode checkpoint: %w", err)
	}

	directory := filepath.Dir(s.path)
	temp, err := os.CreateTemp(directory, ".checkpoint-*.tmp")
	if err != nil {
		return fmt.Errorf("create temp checkpoint: %w", err)
	}
	tempName := temp.Name()
	defer os.Remove(tempName)

	if _, err := temp.Write(data); err != nil {
		_ = temp.Close()
		return fmt.Errorf("write checkpoint: %w", err)
	}
	if err := temp.Sync(); err != nil {
		_ = temp.Close()
		return fmt.Errorf("sync checkpoint: %w", err)
	}
	if err := temp.Close(); err != nil {
		return fmt.Errorf("close checkpoint: %w", err)
	}
	if err := os.Rename(tempName, s.path); err != nil {
		return fmt.Errorf("rename checkpoint: %w", err)
	}
	return nil
}
