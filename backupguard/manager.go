package backupguard

import (
	"context"
	"errors"
	"fmt"
	"sync"
)

// Manager wires the segment log, retention registry, durable checkpoint store
// and keyed registration locks into a reconnectable backup session.
type Manager struct {
	log         *SegmentLog
	registry    *Registry
	checkpoints CheckpointStore

	sessionLocks sync.Map // CursorID -> *RegistrationLock
}

// NewManager creates a backup coordination manager. Nil registry or checkpoint
// store defaults to an in-memory implementation.
func NewManager(log *SegmentLog, registry *Registry, checkpoints CheckpointStore) *Manager {
	if log == nil {
		log = NewSegmentLog()
	}
	if registry == nil {
		registry = NewRegistry()
	}
	if checkpoints == nil {
		checkpoints = NewMemoryCheckpointStore()
	}
	return &Manager{
		log:         log,
		registry:    registry,
		checkpoints: checkpoints,
	}
}

// Log returns the coordinated segment log.
func (m *Manager) Log() *SegmentLog { return m.log }

// Registry returns the retention registry.
func (m *Manager) Registry() *Registry { return m.registry }

// Checkpoints returns the checkpoint store.
func (m *Manager) Checkpoints() CheckpointStore { return m.checkpoints }

// OpenSession loads the durable checkpoint for id, registers or reuses its
// retention cursor, and acquires the cursor's non-blocking registration lock.
//
// A disconnected backup should retain and reuse the returned session rather
// than closing it; calling Run again starts a new connection at the checkpoint
// anchor. Close releases the registration lock and unregisters the cursor.
func (m *Manager) OpenSession(ctx context.Context, id CursorID) (*BackupSession, error) {
	checkpoint, err := m.checkpoints.LoadCheckpoint(ctx, id)
	if err != nil {
		if !errors.Is(err, ErrCheckpointNotFound) {
			return nil, err
		}
		checkpoint = InitialCheckpoint()
	}
	if err := checkpoint.Validate(); err != nil {
		return nil, err
	}

	lockValue, _ := m.sessionLocks.LoadOrStore(id, NewRegistrationLock())
	registrationLock := lockValue.(*RegistrationLock)
	if !registrationLock.TryLock() {
		return nil, fmt.Errorf("%w: cursor %q already has an open backup session", ErrRegistrationBusy, id)
	}

	cursor, _, err := m.registry.RegisterOrGet(id, checkpoint)
	if err != nil {
		registrationLock.Unlock()
		return nil, err
	}

	return &BackupSession{
		manager:      m,
		id:           id,
		cursor:       cursor,
		registration: registrationLock,
	}, nil
}

// BackupSession is one logical backup cursor. Multiple Run calls represent
// successive connections, including reconnects after sink failures.
type BackupSession struct {
	manager      *Manager
	id           CursorID
	cursor       *Cursor
	registration *RegistrationLock

	runMu     sync.Mutex
	closeOnce sync.Once
	closed    bool
}

// ID returns the cursor ID.
func (s *BackupSession) ID() CursorID { return s.id }

// Cursor returns the live retention cursor.
func (s *BackupSession) Cursor() *Cursor { return s.cursor }

// Checkpoint returns the latest confirmed checkpoint.
func (s *BackupSession) Checkpoint() Checkpoint { return s.cursor.Checkpoint() }

// Close releases the session registration lock and removes its retention
// cursor. It is safe to call more than once.
func (s *BackupSession) Close() error {
	s.closeOnce.Do(func() {
		s.manager.registry.Unregister(s.id)
		s.registration.Unlock()
		s.closed = true
	})
	return nil
}

// RunOptions controls one connection attempt.
type RunOptions struct {
	// MaxSegments limits the number of newly confirmed segments in this call.
	// Zero means no batch limit.
	MaxSegments int

	// StopAtSeq stops successfully after confirming this sequence. It is useful
	// for finite stress tests and controlled reconnect boundaries.
	StopAtSeq uint64

	// Follow waits for newly published segments instead of returning
	// ErrCaughtUp when the current next sequence is absent.
	Follow bool
}

// RunReport describes a connection attempt.
type RunReport struct {
	Segments   int
	FirstSeq   uint64
	LastSeq    uint64
	Checkpoint Checkpoint
}

// Run pulls contiguous segments from the log starting at the session
// checkpoint, verifies each segment hash and previous anchor, writes it to
// the sink, persists the checkpoint and advances the retention cursor.
//
// A sink or context error leaves the checkpoint at the last contiguous
// confirmation. The next Run retries the unconfirmed sequence; sink writes are
// expected to be idempotent by sequence.
func (s *BackupSession) Run(ctx context.Context, sink Sink, options RunOptions) (RunReport, error) {
	if sink == nil {
		return RunReport{}, fmt.Errorf("backupguard: sink is nil")
	}
	if options.MaxSegments < 0 {
		return RunReport{}, fmt.Errorf("backupguard: MaxSegments must be non-negative")
	}

	s.runMu.Lock()
	defer s.runMu.Unlock()

	checkpoint := s.cursor.Checkpoint()
	if err := checkpoint.Validate(); err != nil {
		return RunReport{}, err
	}

	report := RunReport{Checkpoint: checkpoint, FirstSeq: checkpoint.NextSeq}
	for report.Segments < options.MaxSegments || options.MaxSegments == 0 {
		if err := ctx.Err(); err != nil {
			report.Checkpoint = s.cursor.Checkpoint()
			return report, err
		}

		nextSeq := checkpoint.NextSeq
		if options.Follow {
			if err := s.manager.log.WaitForNext(ctx, nextSeq); err != nil {
				report.Checkpoint = s.cursor.Checkpoint()
				return report, err
			}
		}

		segment, err := s.manager.log.GetSegment(nextSeq)
		if err != nil {
			if errors.Is(err, ErrSegmentNotFound) && !options.Follow {
				report.Checkpoint = s.cursor.Checkpoint()
				return report, fmt.Errorf("%w: next_seq=%d", ErrCaughtUp, nextSeq)
			}
			report.Checkpoint = s.cursor.Checkpoint()
			return report, err
		}

		nextCheckpoint, err := checkpoint.After(segment)
		if err != nil {
			report.Checkpoint = s.cursor.Checkpoint()
			return report, err
		}

		if err := sink.WriteSegment(ctx, segment); err != nil {
			report.Checkpoint = s.cursor.Checkpoint()
			return report, fmt.Errorf("write segment seq=%d: %w", segment.Seq, err)
		}

		if err := s.manager.checkpoints.SaveCheckpoint(ctx, s.id, nextCheckpoint); err != nil {
			report.Checkpoint = s.cursor.Checkpoint()
			return report, fmt.Errorf("save checkpoint seq=%d: %w", segment.Seq, err)
		}

		if err := s.cursor.Confirm(nextCheckpoint); err != nil {
			report.Checkpoint = s.cursor.Checkpoint()
			return report, err
		}

		checkpoint = nextCheckpoint
		report.Segments++
		report.LastSeq = checkpoint.LastSeq
		report.Checkpoint = checkpoint

		if options.StopAtSeq != 0 && checkpoint.LastSeq >= options.StopAtSeq {
			return report, nil
		}
	}

	return report, nil
}
