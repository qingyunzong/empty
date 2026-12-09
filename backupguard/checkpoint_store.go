package backupguard

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"sync"
)

// MemoryCheckpointStore is a concurrency-safe in-memory CheckpointStore. It is
// useful for tests and single-process reconnect simulation.
type MemoryCheckpointStore struct {
	mu          sync.RWMutex
	checkpoints map[CursorID]Checkpoint
}

// NewMemoryCheckpointStore creates an empty memory checkpoint store.
func NewMemoryCheckpointStore() *MemoryCheckpointStore {
	return &MemoryCheckpointStore{checkpoints: make(map[CursorID]Checkpoint)}
}

// LoadCheckpoint implements CheckpointStore.
func (s *MemoryCheckpointStore) LoadCheckpoint(_ context.Context, id CursorID) (Checkpoint, error) {
	s.mu.RLock()
	defer s.mu.RUnlock()
	checkpoint, ok := s.checkpoints[id]
	if !ok {
		return Checkpoint{}, fmt.Errorf("%w: %q", ErrCheckpointNotFound, id)
	}
	return checkpoint, nil
}

// SaveCheckpoint implements CheckpointStore.
func (s *MemoryCheckpointStore) SaveCheckpoint(_ context.Context, id CursorID, checkpoint Checkpoint) error {
	if err := checkpoint.Validate(); err != nil {
		return err
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	s.checkpoints[id] = checkpoint
	return nil
}

// FileCheckpointStore persists one JSON checkpoint per cursor. The record is
// written to a temporary file, fsynced and atomically renamed.
type FileCheckpointStore struct {
	dir string
	mu  sync.Mutex
}

// NewFileCheckpointStore creates dir with owner-only permissions.
func NewFileCheckpointStore(dir string) (*FileCheckpointStore, error) {
	if err := os.MkdirAll(dir, 0o700); err != nil {
		return nil, fmt.Errorf("backupguard: create checkpoint directory: %w", err)
	}
	return &FileCheckpointStore{dir: dir}, nil
}

// LoadCheckpoint implements CheckpointStore.
func (s *FileCheckpointStore) LoadCheckpoint(_ context.Context, id CursorID) (Checkpoint, error) {
	path := s.path(id)
	data, err := os.ReadFile(path)
	if err != nil {
		if errors.Is(err, os.ErrNotExist) {
			return Checkpoint{}, fmt.Errorf("%w: %q", ErrCheckpointNotFound, id)
		}
		return Checkpoint{}, fmt.Errorf("backupguard: read checkpoint %q: %w", id, err)
	}
	var checkpoint Checkpoint
	if err := json.Unmarshal(data, &checkpoint); err != nil {
		return Checkpoint{}, fmt.Errorf("backupguard: decode checkpoint %q: %w", id, err)
	}
	if err := checkpoint.Validate(); err != nil {
		return Checkpoint{}, fmt.Errorf("backupguard: invalid checkpoint %q: %w", id, err)
	}
	return checkpoint, nil
}

// SaveCheckpoint implements CheckpointStore.
func (s *FileCheckpointStore) SaveCheckpoint(_ context.Context, id CursorID, checkpoint Checkpoint) error {
	if err := checkpoint.Validate(); err != nil {
		return err
	}
	s.mu.Lock()
	defer s.mu.Unlock()

	data, err := json.MarshalIndent(checkpoint, "", "  ")
	if err != nil {
		return fmt.Errorf("backupguard: encode checkpoint %q: %w", id, err)
	}
	data = append(data, '\n')

	temp, err := os.CreateTemp(s.dir, ".checkpoint-*.tmp")
	if err != nil {
		return fmt.Errorf("backupguard: create checkpoint temp file: %w", err)
	}
	tempName := temp.Name()
	cleanup := func() { _ = os.Remove(tempName) }

	if err := temp.Chmod(0o600); err != nil {
		_ = temp.Close()
		cleanup()
		return fmt.Errorf("backupguard: secure checkpoint temp file: %w", err)
	}
	if _, err := temp.Write(data); err != nil {
		_ = temp.Close()
		cleanup()
		return fmt.Errorf("backupguard: write checkpoint: %w", err)
	}
	if err := temp.Sync(); err != nil {
		_ = temp.Close()
		cleanup()
		return fmt.Errorf("backupguard: sync checkpoint: %w", err)
	}
	if err := temp.Close(); err != nil {
		cleanup()
		return fmt.Errorf("backupguard: close checkpoint: %w", err)
	}
	if err := os.Rename(tempName, s.path(id)); err != nil {
		cleanup()
		return fmt.Errorf("backupguard: atomically replace checkpoint: %w", err)
	}
	return nil
}

func (s *FileCheckpointStore) path(id CursorID) string {
	sum := sha256.Sum256([]byte(id))
	return filepath.Join(s.dir, "checkpoint-"+hex.EncodeToString(sum[:])+".json")
}
