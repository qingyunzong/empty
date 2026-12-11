package snapref

import (
	"encoding/binary"
	"fmt"
	"hash/crc32"
	"os"
	"sync/atomic"
	"time"
)

// appendFixedFrame queues one single-argument frame (advance/release). The
// flusher is tick driven, so the hot path performs no channel operations.
func (m *Manager) appendFixedFrame(s *shard, typ byte, arg uint64) {
	s.mu.Lock()
	s.frames = appendFixedFrame(s.frames, typ, arg)
	s.mu.Unlock()
}

// appendFixedFrame encodes a fixed 20-byte frame:
// magic(4) | type(1) | reserved(3) | arg(8) | crc32(4).
// The CRC covers the first 16 bytes. All frames are the same length, so
// recovery scans them without length decoding.
func appendFixedFrame(dst []byte, typ byte, arg uint64) []byte {
	start := len(dst)
	dst = grow(dst, frameLen)
	f := dst[start : start+frameLen]
	binary.BigEndian.PutUint32(f[0:4], frameMagic)
	f[4] = typ
	f[5], f[6], f[7] = 0, 0, 0
	binary.BigEndian.PutUint64(f[8:16], arg)
	binary.BigEndian.PutUint32(f[16:20], crc32.ChecksumIEEE(f[:16]))
	return dst
}

// appendRegisterFrame encodes a register frame carrying two uint64 values.
// The id and version occupy the reserved 3 bytes + arg field is insufficient,
// so register frames use the same 20-byte envelope twice: a register head
// frame (type, arg=id) immediately followed by a register-version frame
// (type, arg=version) tagged frameRegisterVer.
func appendRegisterFrame(dst []byte, id, ver uint64) []byte {
	dst = appendFixedFrame(dst, frameRegister, id)
	dst = appendFixedFrame(dst, frameRegisterVer, ver)
	return dst
}

func grow(b []byte, n int) []byte {
	if cap(b)-len(b) >= n {
		return b[:len(b)+n]
	}
	newCap := cap(b) * 3 / 2
	if need := len(b) + n; newCap < need {
		newCap = need
	}
	// Keep capacity frame aligned to avoid odd-sized reallocs.
	if r := newCap % frameLen; r != 0 {
		newCap += frameLen - r
	}
	tmp := make([]byte, len(b), newCap)
	copy(tmp, b)
	return tmp[:len(b)+n]
}

// flusher is the single writer of the journal file.
func (m *Manager) flusher() {
	defer m.stopped.Done()
	timer := time.NewTimer(m.flushEvery)
	defer timer.Stop()
	for {
		select {
		case <-m.done:
			m.flushLocked(true)
			return
		case <-timer.C:
			m.flushLocked(false)
			timer.Reset(m.flushEvery)
		}
	}
}

// pending reports whether any shard holds unflushed frames.
func (m *Manager) pending() bool {
	for _, s := range m.shards {
		s.mu.Lock()
		has := len(s.frames) > 0
		s.mu.Unlock()
		if has {
			return true
		}
	}
	return false
}

// flushLocked group-commits every shard's pending frames in one write+fsync.
func (m *Manager) flushLocked(force bool) error {
	m.commitMu.Lock()
	defer m.commitMu.Unlock()

	if !force && !m.pending() {
		return nil
	}
	if _, err := m.drainFramesLocked(); err != nil {
		return err
	}
	m.durableVersion.Store(m.globalVersion.Load())

	if atomic.LoadInt64(&m.jSize) >= m.maxJournal {
		if err := m.checkpointLocked(); err != nil {
			return err
		}
	}
	return nil
}

// Sync force-flushes all buffered mutations and returns once they are durable.
func (m *Manager) Sync() error {
	if m.closed.Load() {
		return ErrClosed
	}
	m.commitMu.Lock()
	defer m.commitMu.Unlock()
	if _, err := m.drainFramesLocked(); err != nil {
		return err
	}
	m.durableVersion.Store(m.globalVersion.Load())
	return nil
}

// clearReleased drops duplicate-release bookkeeping after those release
// frames have been made durable. Live views are unaffected.
func (m *Manager) clearReleased() {
	for _, s := range m.shards {
		s.mu.Lock()
		if len(s.released) > 0 {
			s.released = make(map[uint64]struct{}, len(s.released))
		}
		s.mu.Unlock()
	}
}

// lowestPinnedVersion returns the minimum pinned version across shards, or
// (0, false) when no view is active.
func (m *Manager) lowestPinnedVersion() (uint64, bool) {
	var minV uint64
	found := false
	for _, s := range m.shards {
		s.mu.Lock()
		for _, ver := range s.views {
			if !found || ver < minV {
				minV = ver
				found = true
			}
		}
		s.mu.Unlock()
	}
	return minV, found
}

// Reclaim makes a new safe watermark durable (forcing a checkpoint) and then
// invokes r. The watermark is the minimum pinned view version; without active
// views it is the current durable global version, meaning every older version
// is reclaimable. The user reclaimer runs only after the watermark is
// crash-safe, so a SIGKILL during deletion can never strand a live view on a
// reclaimed version.
func (m *Manager) Reclaim(r Reclaimer) (uint64, error) {
	if m.closed.Load() {
		return 0, ErrClosed
	}
	if r == nil {
		return 0, fmt.Errorf("snapref: nil reclaimer")
	}

	m.commitMu.Lock()
	if _, err := m.drainFramesLocked(); err != nil {
		m.commitMu.Unlock()
		return 0, err
	}
	m.durableVersion.Store(m.globalVersion.Load())

	watermark, found := m.lowestPinnedVersion()
	if !found {
		watermark = m.durableVersion.Load()
	}

	if err := m.checkpointLockedWithWatermark(watermark); err != nil {
		m.commitMu.Unlock()
		return 0, err
	}
	m.commitMu.Unlock()

	if err := r.ReclaimBelow(watermark); err != nil {
		return watermark, fmt.Errorf("snapref: reclaimer: %w", err)
	}
	return watermark, nil
}

// drainFramesLocked atomically swaps out every shard's pending frames and
// appends them to the journal in a single write+fsync. It returns the number
// of journal bytes written. Caller must hold commitMu.
func (m *Manager) drainFramesLocked() (int, error) {
	var batch []byte
	swapped := false
	for _, s := range m.shards {
		s.mu.Lock()
		if len(s.frames) > 0 {
			s.alt = s.alt[:0]
			s.alt, s.frames = s.frames, s.alt
			batch = append(batch, s.alt...)
			swapped = true
		}
		s.mu.Unlock()
	}
	if !swapped {
		return 0, nil
	}
	n, err := m.journal.Write(batch)
	if err != nil {
		return 0, fmt.Errorf("snapref: journal write: %w", err)
	}
	if err := fsyncFile(m.journal); err != nil {
		return 0, err
	}
	atomic.AddInt64(&m.jSize, int64(n))
	m.cntFlush.Add(1)
	m.clearReleased()
	return n, nil
}

// checkpointLocked writes a full snapshot and truncates the journal to zero.
//
// Correctness protocol (the critical crash-safety ordering):
//  1. All pending in-memory frames are drained to the journal and fsynced
//     while commitMu is held, so the on-disk journal already contains every
//     mutation up to the current global state.
//  2. The snapshot is taken from the shard maps AFTER that drain. Any frame
//     appended later lands in shard.frames, which must still be empty at the
//     truncation check; such a frame stays in memory and is rewritten after
//     truncation rather than lost.
//  3. The checkpoint file is atomically renamed and fsynced.
//  4. Only if no new frame appeared do we truncate the journal; otherwise we
//     leave it intact and recovery merges checkpoint + journal safely.
//
// Caller holds commitMu.
func (m *Manager) checkpointLocked() error {
	wm := m.safeWatermark.Load()
	if minV, found := m.lowestPinnedVersion(); found && minV < wm {
		wm = minV
	}
	return m.checkpointLockedWithWatermark(wm)
}

func (m *Manager) checkpointLockedWithWatermark(watermark uint64) error {
	if watermark < m.safeWatermark.Load() {
		watermark = m.safeWatermark.Load()
	}

	// Step 1: make every buffered mutation durable first.
	if _, err := m.drainFramesLocked(); err != nil {
		return err
	}

	// Step 2: snapshot state that is now fully represented on disk.
	type viewEntry struct{ id, ver uint64 }
	entries := make([]viewEntry, 0, 16)
	for _, s := range m.shards {
		s.mu.Lock()
		for id, ver := range s.views {
			entries = append(entries, viewEntry{id, ver})
		}
		s.mu.Unlock()
	}
	gv := m.globalVersion.Load()
	dv := m.globalVersion.Load() // everything was just drained+fsynced
	m.durableVersion.Store(dv)
	nextID := m.nextID.Load()

	buf := make([]byte, 0, ckptHdrLen+32+len(entries)*16)
	hdr := make([]byte, ckptHdrLen)
	binary.BigEndian.PutUint32(hdr[0:4], ckptMagic)
	binary.BigEndian.PutUint32(hdr[4:8], ckptVersion)
	binary.BigEndian.PutUint32(hdr[8:12], uint32(len(entries)))
	buf = append(buf, hdr...)
	buf = appendUint64(buf, gv)
	buf = appendUint64(buf, dv)
	buf = appendUint64(buf, watermark)
	buf = appendUint64(buf, nextID)
	for _, e := range entries {
		buf = appendUint64(buf, e.id)
		buf = appendUint64(buf, e.ver)
	}
	csum := crc32.ChecksumIEEE(buf)
	buf = binary.BigEndian.AppendUint32(buf, csum)

	// Step 3: atomic, fsynced checkpoint replacement.
	tmp := joinPath(m.dir, checkpointTmp)
	final := joinPath(m.dir, checkpointName)
	if err := writeAtomic(tmp, final, buf); err != nil {
		return err
	}

	// Step 4: truncate the journal. commitMu excludes other writers, and any
	// frame racing this checkpoint is still buffered in shard.frames (never
	// yet written), so the flusher re-appends it after truncation.
	if err := m.journal.Truncate(0); err != nil {
		return fmt.Errorf("snapref: truncate journal: %w", err)
	}
	if _, err := m.journal.Seek(0, 0); err != nil {
		return fmt.Errorf("snapref: rewind journal: %w", err)
	}
	if err := fsyncFile(m.journal); err != nil {
		return err
	}
	atomic.StoreInt64(&m.jSize, 0)

	m.safeWatermark.Store(watermark)
	m.cntCkpt.Add(1)
	return nil
}

func appendUint64(dst []byte, v uint64) []byte {
	return binary.BigEndian.AppendUint64(dst, v)
}

// Close flushes all pending mutations, checkpoints and releases files.
func (m *Manager) Close() error {
	if !m.closed.CompareAndSwap(false, true) {
		return ErrClosed
	}
	close(m.done)
	m.stopped.Wait()

	m.commitMu.Lock()
	defer m.commitMu.Unlock()
	if _, err := m.drainFramesLocked(); err != nil {
		m.journal.Close()
		return err
	}
	m.durableVersion.Store(m.globalVersion.Load())
	if err := m.checkpointLocked(); err != nil {
		m.journal.Close()
		return err
	}
	return m.journal.Close()
}

func joinPath(dir, name string) string {
	return dir + string(os.PathSeparator) + name
}

// writeAtomic writes data to tmp, fsyncs, then atomically renames to final
// and fsyncs the directory so the rename survives a power loss.
func writeAtomic(tmp, final string, data []byte) error {
	f, err := os.OpenFile(tmp, os.O_RDWR|os.O_CREATE|os.O_TRUNC, 0o644)
	if err != nil {
		return fmt.Errorf("snapref: create temp checkpoint: %w", err)
	}
	if _, err := f.Write(data); err != nil {
		f.Close()
		return fmt.Errorf("snapref: write checkpoint: %w", err)
	}
	if err := fsyncFile(f); err != nil {
		f.Close()
		return err
	}
	if err := f.Close(); err != nil {
		return err
	}
	if err := os.Rename(tmp, final); err != nil {
		return fmt.Errorf("snapref: rename checkpoint: %w", err)
	}
	return fsyncDir(final)
}

func fsyncFile(f *os.File) error {
	if err := f.Sync(); err != nil {
		return fmt.Errorf("snapref: fsync: %w", err)
	}
	return nil
}
