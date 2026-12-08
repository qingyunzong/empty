package deletion

import (
	"fmt"
	"io"
	"os"
	"path/filepath"
	"sync"
)

// Payload encoding flags stored inside WAL frames.
const (
	flagRows   byte = 1 // row-id list
	flagBitmap byte = 2 // packed bitmap words
)

// Default on-disk file names relative to the store directory.
const (
	DefaultWALName      = "deletion.wal"
	DefaultSnapshotName = "deletion.snap"
)

// FaultPoint names accepted by Options.OnFault. Returning a non-nil error from
// a hook aborts the operation at that point; this is the primary test seam for
// fault injection. Returning nil lets the operation proceed.
const (
	// FaultWALCreate fires when a new WAL file is created.
	FaultWALCreate = "wal-create"
	// FaultWALWrite fires after a frame is appended but before it is fsynced,
	// so an injected failure leaves a real torn tail awaiting alignment.
	FaultWALWrite = "wal-write"
	// FaultWALSync fires immediately before every fsync of the WAL.
	FaultWALSync = "wal-sync"
	// FaultSnapshotWrite fires before snapshot payload writes.
	FaultSnapshotWrite = "snapshot-write"
	// FaultSnapshotSync fires before the temp snapshot fsync.
	FaultSnapshotSync = "snapshot-sync"
	// FaultSnapshotRename fires before the atomic rename.
	FaultSnapshotRename = "snapshot-rename"
)

// FaultHook lets tests inject failures at well-defined durability boundaries.
// point is one of the Fault* constants; seq is the WAL sequence number of the
// in-flight mutation (zero for lifecycle events).
type FaultHook func(point string, seq uint64) error

// Options configures a Store. The zero value is usable; Open fills defaults.
type Options struct {
	// WALName / SnapshotName override the default file names.
	WALName      string
	SnapshotName string

	// OnFault, when non-nil, intercepts durability boundaries for fault
	// injection. Production deployments leave it nil.
	OnFault FaultHook

	// OpenWAL, when non-nil, replaces the os.OpenFile call used for the live
	// WAL. Wrappers may simulate partial (torn) writes.
	OpenWAL func(name string, flag int, perm os.FileMode) (WALFile, error)
}

// WALFile is the subset of *os.File operations the store needs. Tests can
// implement it to inject torn writes; production uses *os.File directly.
type WALFile interface {
	io.Writer
	io.Reader
	io.Seeker
	io.Closer
	Name() string
	Sync() error
	Truncate(size int64) error
	Stat() (os.FileInfo, error)
}

// blockState is the live, in-memory bitmap for one row-group block. The words
// slice is owned exclusively by the Store while mu is held; snapshots take
// defensive copies.
type blockState struct {
	id      string
	version uint64 // monotonic version stamped by every durable mutation
	words   []uint64
}

// cloneWords returns an independent copy of the bitmap.
func (b *blockState) cloneWords() []uint64 {
	out := make([]uint64, len(b.words))
	copy(out, b.words)
	return out
}

// Store is a crash-safe deletion bitmap log. It is safe for concurrent use:
// readers never block writers, while writers serialize on mu to keep WAL
// sequence numbers, in-memory state and block versions atomic as a unit.
type Store struct {
	dir      string
	opts     Options
	wal      WALFile
	walPath  string
	snapPath string

	mu     sync.RWMutex
	closed bool
	fault  error // first durability failure; latched until reopen
	seq    uint64
	blocks map[string]*blockState

	snapshotLoaded bool
	snapshotSeq    uint64
	recovery       Stats
}

// lastRecoveryStats returns the statistics produced by the most recent Open.
func (s *Store) lastRecoveryStats() Stats { return s.recovery }

// Open (re)opens a store in dir, replaying any snapshot and WAL and aligning
// the on-disk log by truncating a torn tail. The directory must exist.
func Open(dir string, opts *Options) (*Store, error) {
	if dir == "" {
		return nil, fmt.Errorf("%w: empty directory", ErrInvalidArgument)
	}
	if info, err := os.Stat(dir); err != nil {
		return nil, fmt.Errorf("deletion: stat store dir: %w", err)
	} else if !info.IsDir() {
		return nil, fmt.Errorf("%w: %s is not a directory", ErrInvalidArgument, dir)
	}

	o := Options{}
	if opts != nil {
		o = *opts
	}
	if o.WALName == "" {
		o.WALName = DefaultWALName
	}
	if o.SnapshotName == "" {
		o.SnapshotName = DefaultSnapshotName
	}

	s := &Store{
		dir:      dir,
		opts:     o,
		walPath:  filepath.Join(dir, o.WALName),
		snapPath: filepath.Join(dir, o.SnapshotName),
		blocks:   make(map[string]*blockState),
	}

	if err := s.removeStaleTempSnapshots(); err != nil {
		return nil, err
	}
	if err := s.loadSnapshot(); err != nil {
		return nil, err
	}
	stats, err := s.recoverWAL()
	if err != nil {
		return nil, err
	}
	s.recovery = stats
	return s, nil
}

// faultHook invokes the configured hook, treating a nil hook as a no-op.
func (s *Store) faultHook(point string, seq uint64) error {
	if s.opts.OnFault == nil {
		return nil
	}
	return s.opts.OnFault(point, seq)
}

// markFault latches the first durability error so subsequent mutations fail
// fast instead of diverging in-memory state from the on-disk log.
func (s *Store) markFault(err error) error {
	if err == nil {
		return nil
	}
	if s.fault == nil {
		s.fault = err
	}
	return err
}

// checkWritable must be called with mu held.
func (s *Store) checkWritable() error {
	if s.closed {
		return ErrStoreClosed
	}
	if s.fault != nil {
		return fmt.Errorf("%w: %v", errStoreFaulted, s.fault)
	}
	return nil
}

// nextSeq returns the next monotonic WAL sequence under the write lock.
func (s *Store) nextSeq() uint64 {
	s.seq++
	return s.seq
}

// blockLocked returns the state for id, creating it at version 0 if unknown.
func (s *Store) blockLocked(id string) *blockState {
	b, ok := s.blocks[id]
	if !ok {
		b = &blockState{id: id}
		s.blocks[id] = b
	}
	return b
}

// applyRows marks rows deleted on the in-memory block and bumps its version.
// Callers hold mu and rows are sorted/deduplicated.
func (s *Store) applyRows(id string, version uint64, rows []uint32) error {
	b := s.blockLocked(id)
	if version != 0 && version <= b.version {
		return fmt.Errorf("%w: block %s record version %d <= current %d",
			errVersionMismatch, id, version, b.version)
	}
	for _, row := range rows {
		b.words, _ = setBit(b.words, row)
	}
	b.version = version
	return nil
}

// appendFrame serializes, writes and fsyncs one WAL record atomically as a
// unit. Any failure latches the store fault. Must be called with mu held.
func (s *Store) appendFrame(rec walRecord) error {
	if err := s.checkWritable(); err != nil {
		return err
	}
	frame := encodeWalRecord(rec)
	if _, err := s.wal.Write(frame); err != nil {
		return s.markFault(fmt.Errorf("write WAL: %w", err))
	}
	// Fires after bytes are appended but before they are made durable, so an
	// injected failure leaves a real torn tail for recovery to align.
	if err := s.faultHook(FaultWALWrite, rec.seq); err != nil {
		return s.markFault(fmt.Errorf("fault injection at %s: %w", FaultWALWrite, err))
	}
	if err := s.faultHook(FaultWALSync, rec.seq); err != nil {
		return s.markFault(fmt.Errorf("fault injection at %s: %w", FaultWALSync, err))
	}
	if err := s.wal.Sync(); err != nil {
		return s.markFault(fmt.Errorf("sync WAL: %w", err))
	}
	return nil
}

// DeleteMany deletes the given row ids from blockID. The call is durable and
// visible atomically: rows are sorted/deduplicated, appended as one CRC frame
// and fsynced before the method returns successfully. Duplicate and
// out-of-order ids are accepted; deleting an already deleted row is a no-op.
func (s *Store) DeleteMany(blockID string, rows []uint32) (seq uint64, err error) {
	if blockID == "" {
		return 0, fmt.Errorf("%w: empty block id", ErrInvalidArgument)
	}
	clean := sortDedupRows(rows)

	s.mu.Lock()
	defer s.mu.Unlock()
	if err := s.checkWritable(); err != nil {
		return 0, err
	}
	b := s.blockLocked(blockID)
	newVersion := b.version + 1
	seq = s.nextSeq()

	// Choose the smaller durable representation. Dense fan-out deletes compress
	// dramatically as a packed bitmap; sparse deletes stay as a row-id list.
	bitmapWords := packedWordsForRows(clean)
	bitmapPayload := encodeWords(bitmapWords)
	rowsPayload := encodeRows(clean)
	flag := flagRows
	payload := rowsPayload
	if len(bitmapPayload) < len(rowsPayload) {
		flag = flagBitmap
		payload = bitmapPayload
	}
	rec := walRecord{
		seq:          seq,
		typ:          recDeleteRows,
		flag:         flag,
		blockID:      blockID,
		blockVersion: newVersion,
		payload:      payload,
	}
	if err := s.appendFrame(rec); err != nil {
		return 0, err
	}
	// Reuse the packed bitmap already built for the WAL payload.
	b.words = overlayWords(b.words, bitmapWords)
	b.version = newVersion
	return seq, nil
}

// DeleteWords merges a caller-provided packed bitmap (native words) into the
// block via bitwise OR. It is the high-throughput path for large fan-in
// deletions and shares the same WAL+fsync atomicity as DeleteMany.
func (s *Store) DeleteWords(blockID string, words []uint64) (uint64, error) {
	if blockID == "" {
		return 0, fmt.Errorf("%w: empty block id", ErrInvalidArgument)
	}
	if len(words) == 0 {
		return 0, fmt.Errorf("%w: empty bitmap", ErrInvalidArgument)
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	if err := s.checkWritable(); err != nil {
		return 0, err
	}
	b := s.blockLocked(blockID)
	newVersion := b.version + 1
	seq := s.nextSeq()

	rec := walRecord{
		seq:          seq,
		typ:          recDeleteBitmap,
		flag:         flagBitmap,
		blockID:      blockID,
		blockVersion: newVersion,
		payload:      encodeWords(words),
	}
	if err := s.appendFrame(rec); err != nil {
		return 0, err
	}
	b.words = overlayWords(b.words, words)
	b.version = newVersion
	return seq, nil
}

// Delete deletes a single row. It is a thin, atomic convenience wrapper.
func (s *Store) Delete(blockID string, row uint32) (uint64, error) {
	return s.DeleteMany(blockID, []uint32{row})
}

// IsDeleted reports whether row is marked deleted in the current live state.
// It takes a read lock and never blocks a concurrent writer.
func (s *Store) IsDeleted(blockID string, row uint32) (bool, error) {
	s.mu.RLock()
	defer s.mu.RUnlock()
	if s.closed {
		return false, ErrStoreClosed
	}
	b, ok := s.blocks[blockID]
	if !ok {
		return false, nil
	}
	idx := int(row / wordBits)
	if idx >= len(b.words) {
		return false, nil
	}
	return b.words[idx]&(uint64(1)<<(row%wordBits)) != 0, nil
}

// BlockVersion returns the current version stamped on a block's bitmap.
// Unknown blocks report version 0, matching a freshly created row group.
func (s *Store) BlockVersion(blockID string) (uint64, error) {
	s.mu.RLock()
	defer s.mu.RUnlock()
	if s.closed {
		return 0, ErrStoreClosed
	}
	if b, ok := s.blocks[blockID]; ok {
		return b.version, nil
	}
	return 0, nil
}

// DeletedCount returns the number of deleted rows currently held for a block.
func (s *Store) DeletedCount(blockID string) (uint64, error) {
	s.mu.RLock()
	defer s.mu.RUnlock()
	if s.closed {
		return 0, ErrStoreClosed
	}
	if b, ok := s.blocks[blockID]; ok {
		return countSet(b.words), nil
	}
	return 0, nil
}

// Stats describes the outcome of crash recovery.
type Stats struct {
	// SnapshotLoaded reports whether a valid snapshot was the replay baseline.
	SnapshotLoaded bool
	// SnapshotSeq is the sequence number covered by the loaded snapshot.
	SnapshotSeq uint64
	// RecordsReplayed is the number of WAL frames applied after the snapshot.
	RecordsReplayed int
	// TornTailTruncated reports that an incomplete final frame was removed.
	TornTailTruncated bool
	// LastGoodOffset is the file offset up to which the WAL is valid.
	LastGoodOffset int64
	// LastSeq is the highest durable sequence number after recovery.
	LastSeq uint64
}
