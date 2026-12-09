package mvccwatermark

import (
	"encoding/json"
	"errors"
	"fmt"
	"hash/crc32"
	"os"
	"path/filepath"
	"sync"
)

const LandmarkFormatVersion uint32 = 1

var (
	// ErrLandmarkNotFound is returned when no durable landmark file exists.
	ErrLandmarkNotFound = errors.New("mvccwatermark: cleanup landmark not found")
	// ErrLandmarkChecksum is returned when a landmark file is truncated or corrupt.
	ErrLandmarkChecksum = errors.New("mvccwatermark: cleanup landmark checksum mismatch")
	// ErrLandmarkFormat is returned for an unsupported landmark format or stage.
	ErrLandmarkFormat = errors.New("mvccwatermark: invalid cleanup landmark")
)

// Stage describes how far a durable cleanup boundary has been published.
type Stage string

const (
	// StagePrepared records a planned boundary before destructive execution.
	StagePrepared Stage = "prepared"
	// StageCommitted records that the cleanup cycle reached the boundary.
	StageCommitted Stage = "committed"
)

// Landmark is the durable safe-cleanup boundary for one GC epoch.
type Landmark struct {
	FormatVersion uint32 `json:"format_version"`
	Epoch         uint64 `json:"epoch"`
	Stage         Stage  `json:"stage"`

	// Boundary is the storage sequence coordinate covered by this cleanup cycle.
	Boundary Seq `json:"boundary"`

	// Watermark is the conservative registry watermark observed by the cycle.
	Watermark Seq `json:"watermark"`

	Checksum uint32 `json:"checksum"`
}

type landmarkPayload struct {
	FormatVersion uint32 `json:"format_version"`
	Epoch         uint64 `json:"epoch"`
	Stage         Stage  `json:"stage"`
	Boundary      Seq    `json:"boundary"`
	Watermark     Seq    `json:"watermark"`
}

func (m Landmark) payload() landmarkPayload {
	return landmarkPayload{
		FormatVersion: m.FormatVersion,
		Epoch:         m.Epoch,
		Stage:         m.Stage,
		Boundary:      m.Boundary,
		Watermark:     m.Watermark,
	}
}

func (m Landmark) checksum() uint32 {
	data, err := json.Marshal(m.payload())
	if err != nil {
		panic(fmt.Sprintf("mvccwatermark: cannot encode landmark: %v", err))
	}
	return crc32.ChecksumIEEE(data)
}

// Validate checks format, stage, and checksum.
func (m Landmark) Validate() error {
	if m.FormatVersion != LandmarkFormatVersion {
		return fmt.Errorf("%w: unsupported version %d", ErrLandmarkFormat, m.FormatVersion)
	}
	if m.Stage != StagePrepared && m.Stage != StageCommitted {
		return fmt.Errorf("%w: unknown stage %q", ErrLandmarkFormat, m.Stage)
	}
	if m.Boundary == InvalidSeq {
		return fmt.Errorf("%w: zero boundary", ErrLandmarkFormat)
	}
	if m.Checksum != m.checksum() {
		return ErrLandmarkChecksum
	}
	return nil
}

// LandmarkStore persists landmarks as a single checksummed JSON file.
//
// Writes use a temp file in the same directory, fsync the file, atomically
// rename it, and fsync the parent directory. A crash therefore leaves either
// the previous valid landmark or the new valid landmark, never a torn JSON file.
type LandmarkStore struct {
	path string
	mu   sync.Mutex
}

// NewLandmarkStore opens (and if necessary creates) the directory containing path.
func NewLandmarkStore(path string) (*LandmarkStore, error) {
	if path == "" {
		return nil, errors.New("mvccwatermark: landmark path is empty")
	}
	parent := filepath.Dir(path)
	if err := os.MkdirAll(parent, 0o755); err != nil {
		return nil, fmt.Errorf("mvccwatermark: create landmark directory: %w", err)
	}
	return &LandmarkStore{path: path}, nil
}

// Path returns the landmark file path.
func (s *LandmarkStore) Path() string {
	return s.path
}

// Load reads and validates the latest landmark.
func (s *LandmarkStore) Load() (Landmark, error) {
	data, err := os.ReadFile(s.path)
	if err != nil {
		if errors.Is(err, os.ErrNotExist) {
			return Landmark{}, ErrLandmarkNotFound
		}
		return Landmark{}, fmt.Errorf("mvccwatermark: read landmark: %w", err)
	}

	var landmark Landmark
	if err := json.Unmarshal(data, &landmark); err != nil {
		return Landmark{}, fmt.Errorf("mvccwatermark: decode landmark: %w", err)
	}
	if err := landmark.Validate(); err != nil {
		return Landmark{}, err
	}
	return landmark, nil
}

// Save persists an explicitly constructed landmark. The format version and
// checksum are filled by the store.
func (s *LandmarkStore) Save(landmark Landmark) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.persist(landmark)
}

// Advance loads the previous epoch, increments it, and persists a new landmark.
// The boundary must not move backwards relative to the last persisted boundary.
func (s *LandmarkStore) Advance(stage Stage, boundary Seq, watermark Seq) (Landmark, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if boundary == InvalidSeq {
		return Landmark{}, fmt.Errorf("%w: zero boundary", ErrLandmarkFormat)
	}

	epoch := uint64(1)
	if previous, err := s.loadLocked(); err == nil {
		epoch = previous.Epoch + 1
		if boundary < previous.Boundary {
			return Landmark{}, fmt.Errorf(
				"mvccwatermark: landmark boundary regression: %d < %d",
				boundary, previous.Boundary,
			)
		}
	} else if !errors.Is(err, ErrLandmarkNotFound) {
		return Landmark{}, err
	}

	landmark := Landmark{
		FormatVersion: LandmarkFormatVersion,
		Epoch:         epoch,
		Stage:         stage,
		Boundary:      boundary,
		Watermark:     watermark,
	}
	if err := s.persist(landmark); err != nil {
		return Landmark{}, err
	}
	landmark.Checksum = landmark.checksum()
	return landmark, nil
}

func (s *LandmarkStore) loadLocked() (Landmark, error) {
	return s.Load()
}

func (s *LandmarkStore) persist(landmark Landmark) error {
	landmark.FormatVersion = LandmarkFormatVersion
	landmark.Checksum = landmark.checksum()
	data, err := json.MarshalIndent(landmark, "", "  ")
	if err != nil {
		return fmt.Errorf("mvccwatermark: encode landmark: %w", err)
	}
	data = append(data, '\n')

	parent := filepath.Dir(s.path)
	tmp, err := os.CreateTemp(parent, ".landmark-*.tmp")
	if err != nil {
		return fmt.Errorf("mvccwatermark: create landmark temp file: %w", err)
	}
	tmpName := tmp.Name()
	cleanup := true
	defer func() {
		if cleanup {
			_ = os.Remove(tmpName)
		}
	}()

	if _, err := tmp.Write(data); err != nil {
		_ = tmp.Close()
		return fmt.Errorf("mvccwatermark: write landmark: %w", err)
	}
	if err := tmp.Sync(); err != nil {
		_ = tmp.Close()
		return fmt.Errorf("mvccwatermark: fsync landmark: %w", err)
	}
	if err := tmp.Close(); err != nil {
		return fmt.Errorf("mvccwatermark: close landmark temp file: %w", err)
	}

	if err := os.Rename(tmpName, s.path); err != nil {
		return fmt.Errorf("mvccwatermark: rename landmark: %w", err)
	}
	cleanup = false

	if directory, err := os.Open(parent); err == nil {
		_ = directory.Sync()
		_ = directory.Close()
	}
	return nil
}

// RecoveryWatermark combines a durable landmark from a previous process epoch
// with the current registry watermark. After a crash the old in-memory leases
// are gone; the persisted value is used only as a conservative first-recovery
// floor. The next committed GC landmark replaces it.
func RecoveryWatermark(previous Landmark, current *Registry) Seq {
	currentWatermark := current.Watermark()
	if previous.Watermark == InvalidSeq {
		return currentWatermark
	}
	if currentWatermark == NoWatermark {
		return previous.Watermark
	}
	return minSeq(currentWatermark, previous.Watermark)
}
