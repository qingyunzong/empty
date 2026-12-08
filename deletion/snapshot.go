package deletion

import (
	"encoding/binary"
	"fmt"
	"hash/crc32"
	"os"
	"path/filepath"
)

// Snapshot binary layout (all integers little-endian):
//
//	header (20 bytes):
//	  magic    uint32  snapMagic
//	  version  uint32  snapshot format version
//	  seq      uint64  highest WAL sequence covered
//	  blocks   uint32  number of block sections
//	per block:
//	  idLen    uint32
//	  id       [idLen]bytes
//	  version  uint64  block bitmap version
//	  nWords   uint32
//	  words    [nWords]uint64
//	trailer:
//	  crc32    uint32  IEEE CRC over every preceding byte
const (
	snapMagic      = uint32(0x534e4150) // "SNAP"
	snapVersion    = uint32(1)
	snapHeaderLen  = 20
	snapTempSuffix = ".tmp"
)

// snapBlock is one block section as held inside a snapshot.
type snapBlock struct {
	id      string
	version uint64
	words   []uint64
}

// loadSnapshot applies the on-disk snapshot as the replay baseline. A missing
// snapshot is normal for a fresh store; a corrupt one is fatal because its WAL
// may already have been truncated by a previous checkpoint, so ignoring it
// could resurrect rows.
func (s *Store) loadSnapshot() error {
	s.snapshotLoaded = false
	s.snapshotSeq = 0

	data, err := os.ReadFile(s.snapPath)
	if err != nil {
		if os.IsNotExist(err) {
			return nil
		}
		return fmt.Errorf("read snapshot: %w", err)
	}
	blocks, seq, err := decodeSnapshot(data)
	if err != nil {
		return err
	}
	for _, blk := range blocks {
		s.blocks[blk.id] = &blockState{
			id:      blk.id,
			version: blk.version,
			words:   append([]uint64(nil), blk.words...),
		}
	}
	s.seq = seq
	s.snapshotSeq = seq
	s.snapshotLoaded = true
	return nil
}

// removeStaleTempSnapshots deletes leftovers from a crash during checkpoint.
func (s *Store) removeStaleTempSnapshots() error {
	pattern := s.opts.SnapshotName + snapTempSuffix
	matches, err := filepath.Glob(filepath.Join(s.dir, pattern+"*"))
	if err != nil {
		return fmt.Errorf("scan stale snapshots: %w", err)
	}
	for _, name := range matches {
		if err := os.Remove(name); err != nil && !os.IsNotExist(err) {
			return fmt.Errorf("remove stale snapshot %s: %w", name, err)
		}
	}
	return nil
}

// encodeSnapshot serializes a consistent snapshot taken under the write lock.
func encodeSnapshot(seq uint64, blocks []snapBlock) []byte {
	size := snapHeaderLen + 4 // fixed header plus CRC trailer
	for _, blk := range blocks {
		size += 4 + len(blk.id) + 8 + 4 + 8*len(blk.words)
	}
	// Pre-allocate the header so the magic fields occupy fixed offsets instead
	// of being appended after a zero-length start.
	buf := make([]byte, snapHeaderLen)

	putU64 := func(v uint64) {
		var b [8]byte
		binary.LittleEndian.PutUint64(b[:], v)
		buf = append(buf, b[:]...)
	}
	putU32 := func(v uint32) {
		var b [4]byte
		binary.LittleEndian.PutUint32(b[:], v)
		buf = append(buf, b[:]...)
	}

	binary.BigEndian.PutUint32(buf[0:4], snapMagic)
	binary.BigEndian.PutUint32(buf[4:8], snapVersion)
	binary.LittleEndian.PutUint64(buf[8:16], seq)
	binary.LittleEndian.PutUint32(buf[16:20], uint32(len(blocks)))
	for _, blk := range blocks {
		putU32(uint32(len(blk.id)))
		buf = append(buf, blk.id...)
		putU64(blk.version)
		putU32(uint32(len(blk.words)))
		for _, w := range blk.words {
			putU64(w)
		}
	}
	crc := crc32.Checksum(buf, crcTable)
	putU32(crc)
	return buf
}

// decodeSnapshot validates and parses a snapshot, rejecting any truncation or
// CRC mismatch so a half-written file can never become a trusted baseline.
func decodeSnapshot(data []byte) ([]snapBlock, uint64, error) {
	if len(data) < snapHeaderLen+4 {
		return nil, 0, fmt.Errorf("%w: file too short", errCorruptSnapshot)
	}
	wantCRC := binary.LittleEndian.Uint32(data[len(data)-4:])
	if got := crc32.Checksum(data[:len(data)-4], crcTable); got != wantCRC {
		return nil, 0, fmt.Errorf("%w: CRC mismatch", errCorruptSnapshot)
	}
	if binary.BigEndian.Uint32(data[0:4]) != snapMagic {
		return nil, 0, fmt.Errorf("%w: bad magic", errCorruptSnapshot)
	}
	if binary.BigEndian.Uint32(data[4:8]) != snapVersion {
		return nil, 0, fmt.Errorf("%w: unsupported version", errCorruptSnapshot)
	}
	seq := binary.LittleEndian.Uint64(data[8:16])
	nBlocks := binary.LittleEndian.Uint32(data[16:20])

	pos := snapHeaderLen
	limit := len(data) - 4
	blocks := make([]snapBlock, 0, nBlocks)
	for i := uint32(0); i < nBlocks; i++ {
		if pos+4 > limit {
			return nil, 0, fmt.Errorf("%w: truncated block %d", errCorruptSnapshot, i)
		}
		idLen := int(binary.LittleEndian.Uint32(data[pos : pos+4]))
		pos += 4
		if idLen == 0 || pos+idLen+12 > limit {
			return nil, 0, fmt.Errorf("%w: bad block id length", errCorruptSnapshot)
		}
		blk := snapBlock{id: string(data[pos : pos+idLen])}
		pos += idLen
		blk.version = binary.LittleEndian.Uint64(data[pos : pos+8])
		pos += 8
		nWords := int(binary.LittleEndian.Uint32(data[pos : pos+4]))
		pos += 4
		if pos+8*nWords > limit {
			return nil, 0, fmt.Errorf("%w: truncated bitmap", errCorruptSnapshot)
		}
		blk.words = make([]uint64, nWords)
		for j := 0; j < nWords; j++ {
			blk.words[j] = binary.LittleEndian.Uint64(data[pos : pos+8])
			pos += 8
		}
		blocks = append(blocks, blk)
	}
	if pos != limit {
		return nil, 0, fmt.Errorf("%w: %d trailing bytes", errCorruptSnapshot, limit-pos)
	}
	return blocks, seq, nil
}

// Checkpoint performs background-safe log compaction. It atomically:
//
//  1. captures every live bitmap under the write lock (no mutation can land
//     between capture and truncation),
//  2. writes, fsyncs and renames a CRC-protected snapshot,
//  3. truncates the WAL back to its header and appends a checkpoint marker,
//     both fsynced, then fsyncs the directory.
//
// A crash at any point leaves either the old snapshot+WAL or the new snapshot
// with a truncatable WAL. Deletes are monotone OR merges, so replaying
// pre-checkpoint frames after a crash is harmless rather than resurrecting.
func (s *Store) Checkpoint() (seq uint64, err error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if err := s.checkWritable(); err != nil {
		return 0, err
	}

	blocks := make([]snapBlock, 0, len(s.blocks))
	for id, b := range s.blocks {
		blocks = append(blocks, snapBlock{
			id:      id,
			version: b.version,
			words:   b.cloneWords(),
		})
	}
	seq = s.seq
	payload := encodeSnapshot(seq, blocks)

	tmpPath := s.snapPath + snapTempSuffix
	if err := s.faultHook(FaultSnapshotWrite, seq); err != nil {
		return 0, fmt.Errorf("fault injection at %s: %w", FaultSnapshotWrite, err)
	}
	f, err := os.OpenFile(tmpPath, os.O_CREATE|os.O_RDWR|os.O_TRUNC, 0o600)
	if err != nil {
		return 0, fmt.Errorf("create snapshot temp: %w", err)
	}
	if _, err := f.Write(payload); err != nil {
		f.Close()
		return 0, s.markFault(fmt.Errorf("write snapshot: %w", err))
	}
	if err := s.faultHook(FaultSnapshotSync, seq); err != nil {
		f.Close()
		return 0, fmt.Errorf("fault injection at %s: %w", FaultSnapshotSync, err)
	}
	if err := f.Sync(); err != nil {
		f.Close()
		return 0, s.markFault(fmt.Errorf("sync snapshot: %w", err))
	}
	if err := f.Close(); err != nil {
		return 0, s.markFault(err)
	}

	if err := s.faultHook(FaultSnapshotRename, seq); err != nil {
		return 0, fmt.Errorf("fault injection at %s: %w", FaultSnapshotRename, err)
	}
	if err := os.Rename(tmpPath, s.snapPath); err != nil {
		return 0, s.markFault(fmt.Errorf("rename snapshot: %w", err))
	}
	if err := syncDir(s.dir); err != nil {
		return 0, s.markFault(fmt.Errorf("sync dir after snapshot: %w", err))
	}

	// Snapshot is durable: cut the WAL while still holding every writer out.
	if err := s.wal.Truncate(int64(walHeaderLen)); err != nil {
		return 0, s.markFault(fmt.Errorf("truncate WAL: %w", err))
	}
	if err := s.wal.Sync(); err != nil {
		return 0, s.markFault(fmt.Errorf("sync truncated WAL: %w", err))
	}
	marker := encodeWalRecord(walRecord{
		seq:          seq,
		typ:          recCheckpointV1,
		blockID:      "",
		blockVersion: 0,
	})
	if _, err := s.wal.Write(marker); err != nil {
		return 0, s.markFault(fmt.Errorf("write checkpoint marker: %w", err))
	}
	if err := s.wal.Sync(); err != nil {
		return 0, s.markFault(fmt.Errorf("sync checkpoint marker: %w", err))
	}
	s.snapshotLoaded = true
	s.snapshotSeq = seq
	return seq, nil
}

// Snapshot returns an immutable, point-in-time view of all block bitmaps. The
// returned view is safe to retain for arbitrary long and is never affected by
// later deletes, checkpoints or block compaction: all bitmap words are copied.
func (s *Store) Snapshot() (*Snapshot, error) {
	s.mu.RLock()
	defer s.mu.RUnlock()
	if s.closed {
		return nil, ErrStoreClosed
	}
	snap := &Snapshot{
		seq:    s.seq,
		blocks: make(map[string]snapBlock, len(s.blocks)),
	}
	for id, b := range s.blocks {
		snap.blocks[id] = snapBlock{
			id:      id,
			version: b.version,
			words:   b.cloneWords(),
		}
	}
	return snap, nil
}

// Snapshot is an immutable reader over a historical bitmap state.
type Snapshot struct {
	seq    uint64
	blocks map[string]snapBlock
}

// Seq returns the WAL sequence the snapshot was taken at.
func (s *Snapshot) Seq() uint64 { return s.seq }

// IsDeleted reports whether row was deleted in this historical view.
func (s *Snapshot) IsDeleted(blockID string, row uint32) bool {
	b, ok := s.blocks[blockID]
	if !ok {
		return false
	}
	idx := int(row / wordBits)
	if idx >= len(b.words) {
		return false
	}
	return b.words[idx]&(uint64(1)<<(row%wordBits)) != 0
}

// BlockVersion returns the bitmap version of a block in this view.
func (s *Snapshot) BlockVersion(blockID string) (uint64, bool) {
	b, ok := s.blocks[blockID]
	return b.version, ok
}

// DeletedCount returns the number of deleted rows recorded for a block.
func (s *Snapshot) DeletedCount(blockID string) uint64 {
	if b, ok := s.blocks[blockID]; ok {
		return countSet(b.words)
	}
	return 0
}

// Words returns a defensive copy of the packed bitmap for a block. The second
// result is false for unknown blocks.
func (s *Snapshot) Words(blockID string) ([]uint64, bool) {
	b, ok := s.blocks[blockID]
	if !ok {
		return nil, false
	}
	out := make([]uint64, len(b.words))
	copy(out, b.words)
	return out, true
}

// BlockIDs lists every block present in the snapshot.
func (s *Snapshot) BlockIDs() []string {
	ids := make([]string, 0, len(s.blocks))
	for id := range s.blocks {
		ids = append(ids, id)
	}
	return ids
}

// Close flushes and releases the live WAL handle. It does not checkpoint; the
// full deletion history remains durable in the WAL for the next Open.
func (s *Store) Close() error {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.closed {
		return ErrStoreClosed
	}
	s.closed = true
	if s.wal == nil {
		return nil
	}
	return s.wal.Close()
}
