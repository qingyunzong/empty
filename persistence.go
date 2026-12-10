package mvcc

import (
	"bytes"
	"encoding/binary"
	"fmt"
	"hash/crc32"
	"io"
	"os"
	"path/filepath"
	"sort"
	"sync"
)

const (
	checkpointMagic   = "MVSNAP01"
	checkpointVersion = uint32(1)

	// WAL record layout (all integers little endian):
	//   0..4   total length including header
	//   4..8   CRC32 of bytes 8..total
	//   8..9   record type
	//   9..12  reserved
	//   12..16 key length
	//   16..20 value length
	//   20..24 reserved
	//   24..32 sequence
	//   32..   key bytes followed by value bytes
	walHeaderSize = 32
	walPut        = uint8(1)
	walDelete     = uint8(2)

	maxWALRecord = 1 << 28
)

type wal struct {
	path       string
	file       *os.File
	syncWrites bool
	mu         sync.Mutex
	fileSize   int64
}

var walRecordPool = sync.Pool{
	New: func() any {
		b := make([]byte, 0, 256)
		return &b
	},
}

func openWAL(path string, syncWrites bool) (*wal, error) {
	f, err := os.OpenFile(path, os.O_CREATE|os.O_RDWR|os.O_APPEND, 0o600)
	if err != nil {
		return nil, fmt.Errorf("mvcc: open WAL: %w", err)
	}
	size := int64(0)
	if st, statErr := f.Stat(); statErr == nil {
		size = st.Size()
	}
	return &wal{path: path, file: f, syncWrites: syncWrites, fileSize: size}, nil
}

func encodeWALRecord(dst []byte, seq uint64, typ uint8, key string, val []byte) []byte {
	total := walHeaderSize + len(key) + len(val)
	if cap(dst) < total {
		dst = make([]byte, total)
	} else {
		dst = dst[:total]
	}
	buf := dst
	binary.LittleEndian.PutUint32(buf[0:4], uint32(total))
	buf[8] = typ
	binary.LittleEndian.PutUint32(buf[12:16], uint32(len(key)))
	binary.LittleEndian.PutUint32(buf[16:20], uint32(len(val)))
	binary.LittleEndian.PutUint64(buf[24:32], seq)
	copy(buf[walHeaderSize:], key)
	copy(buf[walHeaderSize+len(key):], val)
	crc := crc32.ChecksumIEEE(buf[8:])
	binary.LittleEndian.PutUint32(buf[4:8], crc)
	return buf
}

func (w *wal) append(seq uint64, typ uint8, key string, val []byte) error {
	w.mu.Lock()
	defer w.mu.Unlock()
	if w.file == nil {
		return ErrClosed
	}
	bp := walRecordPool.Get().(*[]byte)
	rec := encodeWALRecord((*bp)[:0], seq, typ, key, val)
	defer func() {
		*bp = rec[:0]
		walRecordPool.Put(bp)
	}()
	before := w.fileSize
	if _, err := w.file.Write(rec); err != nil {
		// The failed record may have been partially written. Restore the
		// previous end so a restart cannot observe a mutation that was
		// reported as failed.
		_ = w.file.Truncate(before)
		w.fileSize = before
		return fmt.Errorf("mvcc: append WAL: %w", err)
	}
	w.fileSize += int64(len(rec))
	if w.syncWrites {
		if err := w.file.Sync(); err != nil {
			_ = w.file.Truncate(before)
			w.fileSize = before
			return fmt.Errorf("mvcc: sync WAL: %w", err)
		}
	}
	return nil
}

func (w *wal) sync() error {
	w.mu.Lock()
	defer w.mu.Unlock()
	if w.file == nil {
		return ErrClosed
	}
	return w.file.Sync()
}

func (w *wal) truncate() error {
	w.mu.Lock()
	defer w.mu.Unlock()
	if w.file == nil {
		return ErrClosed
	}
	if err := w.file.Truncate(0); err != nil {
		return fmt.Errorf("mvcc: truncate WAL: %w", err)
	}
	if err := w.file.Sync(); err != nil {
		return fmt.Errorf("mvcc: sync truncated WAL: %w", err)
	}
	w.fileSize = 0
	return nil
}

func (w *wal) close() error {
	if w == nil {
		return nil
	}
	w.mu.Lock()
	defer w.mu.Unlock()
	if w.file == nil {
		return nil
	}
	err := w.file.Close()
	w.file = nil
	w.fileSize = 0
	return err
}

func (w *wal) size() int64 {
	if w == nil {
		return 0
	}
	w.mu.Lock()
	defer w.mu.Unlock()
	if w.file == nil {
		return 0
	}
	return w.fileSize
}

// recover loads the newest checkpoint and replays the WAL prefix after it.
// A torn final WAL record is truncated; a torn checkpoint never becomes
// visible because checkpoints are renamed atomically.
func (idx *Index) recover() error {
	cpPath := filepath.Join(idx.path, "SNAPSHOT")
	if err := idx.loadCheckpoint(cpPath); err != nil && !os.IsNotExist(err) {
		return err
	}
	walPath := filepath.Join(idx.path, "WAL")
	if err := idx.replayWAL(walPath, idx.opts.ReadOnly); err != nil {
		return err
	}
	return nil
}

func (idx *Index) loadCheckpoint(path string) error {
	data, err := os.ReadFile(path)
	if err != nil {
		return err
	}
	if len(data) < 36 {
		return fmt.Errorf("%w: checkpoint too short", ErrCorrupt)
	}
	if string(data[:8]) != checkpointMagic {
		return fmt.Errorf("%w: bad checkpoint magic", ErrCorrupt)
	}
	if binary.LittleEndian.Uint32(data[8:12]) != checkpointVersion {
		return fmt.Errorf("%w: unsupported checkpoint version", ErrCorrupt)
	}
	seq := binary.LittleEndian.Uint64(data[16:24])
	count := binary.LittleEndian.Uint64(data[24:32])
	body := data[32 : len(data)-4]
	stored := binary.LittleEndian.Uint32(data[len(data)-4:])
	if crc32.ChecksumIEEE(data[:len(data)-4]) != stored {
		return fmt.Errorf("%w: checkpoint checksum mismatch", ErrCorrupt)
	}
	off := 0
	for i := uint64(0); i < count; i++ {
		if off+8 > len(body) {
			return fmt.Errorf("%w: truncated checkpoint record", ErrCorrupt)
		}
		keyLen := int(binary.LittleEndian.Uint32(body[off : off+4]))
		valLen := int(binary.LittleEndian.Uint32(body[off+4 : off+8]))
		off += 8
		if keyLen < 0 || valLen < 0 || keyLen > len(body)-off {
			return fmt.Errorf("%w: invalid checkpoint record length", ErrCorrupt)
		}
		key := string(body[off : off+keyLen])
		off += keyLen
		if valLen > len(body)-off {
			return fmt.Errorf("%w: invalid checkpoint value length", ErrCorrupt)
		}
		val := cloneBytes(body[off : off+valLen])
		off += valLen
		idx.loadCheckpointEntry(seq, key, val)
	}
	if off != len(body) {
		return fmt.Errorf("%w: trailing checkpoint bytes", ErrCorrupt)
	}
	idx.seq.Store(seq)
	return nil
}

func (idx *Index) replayWAL(path string, readOnly bool) error {
	flags := os.O_RDWR
	if readOnly {
		flags = os.O_RDONLY
	}
	f, err := os.OpenFile(path, flags, 0o600)
	if err != nil {
		if os.IsNotExist(err) {
			return nil
		}
		return fmt.Errorf("mvcc: open WAL for replay: %w", err)
	}
	defer f.Close()

	checkpointSeq := idx.seq.Load()
	var offset int64
	var lastSeq uint64
	for {
		hdr := make([]byte, walHeaderSize)
		n, err := io.ReadFull(f, hdr)
		if err == io.EOF {
			break
		}
		if err == io.ErrUnexpectedEOF {
			break
		}
		if err != nil {
			return fmt.Errorf("mvcc: read WAL: %w", err)
		}
		if n != walHeaderSize {
			break
		}
		total := int64(binary.LittleEndian.Uint32(hdr[0:4]))
		crc := binary.LittleEndian.Uint32(hdr[4:8])
		typ := hdr[8]
		keyLen := int64(binary.LittleEndian.Uint32(hdr[12:16]))
		valLen := int64(binary.LittleEndian.Uint32(hdr[16:20]))
		seq := binary.LittleEndian.Uint64(hdr[24:32])
		if total < walHeaderSize || total > maxWALRecord || keyLen < 0 || valLen < 0 || total != walHeaderSize+keyLen+valLen {
			break
		}
		payload := make([]byte, keyLen+valLen)
		if _, err := io.ReadFull(f, payload); err != nil {
			break
		}
		want := crc32.ChecksumIEEE(hdr[8:32])
		want = crc32.Update(want, crc32.IEEETable, payload)
		if want != crc {
			break
		}
		key := string(payload[:keyLen])
		val := payload[keyLen:]
		if typ != walPut && typ != walDelete {
			break
		}
		if seq > checkpointSeq && seq > lastSeq {
			switch typ {
			case walPut:
				idx.replayPut(seq, key, cloneBytes(val))
			case walDelete:
				idx.replayDelete(seq, key)
			}
			lastSeq = seq
		} else if seq > lastSeq {
			lastSeq = seq
		}
		offset += total
	}

	// offset is the end of the last complete, checksummed record.
	if !readOnly {
		if st, err := f.Stat(); err == nil && st.Size() > offset {
			if err := f.Truncate(offset); err != nil {
				return fmt.Errorf("mvcc: truncate torn WAL tail: %w", err)
			}
		}
	}
	return nil
}

// Sync flushes the WAL to stable storage.
func (idx *Index) Sync() error {
	if idx.wal == nil {
		if idx.opts.ReadOnly && idx.path != "" {
			return ErrReadOnly
		}
		return ErrNotPersistent
	}
	return idx.wal.sync()
}

// Flush is an alias for Sync.
func (idx *Index) Flush() error { return idx.Sync() }

// Checkpoint writes a complete checkpoint and truncates the WAL. It is
// crash-safe: the previous checkpoint remains valid until the new one is
// atomically renamed into place, and WAL replay remains valid until truncate.
func (idx *Index) Checkpoint() error {
	if idx.opts.ReadOnly {
		return ErrReadOnly
	}
	if idx.wal == nil {
		return ErrNotPersistent
	}
	idx.writeMu.Lock()
	defer idx.writeMu.Unlock()
	if idx.closed.Load() {
		return ErrClosed
	}
	return idx.checkpointLocked()
}

func (idx *Index) checkpointLocked() error {
	if idx.wal == nil {
		return ErrNotPersistent
	}
	seq := idx.seq.Load()
	var buf bytes.Buffer
	buf.WriteString(checkpointMagic)
	_ = binary.Write(&buf, binary.LittleEndian, checkpointVersion)
	_ = binary.Write(&buf, binary.LittleEndian, uint32(0))
	_ = binary.Write(&buf, binary.LittleEndian, seq)

	// Count live keys first so the header is fixed-size.
	type pair struct {
		key string
		val []byte
	}
	var pairs []pair
	for i := range idx.shards {
		sh := &idx.shards[i]
		sh.mu.RLock()
		for k, v := range sh.entries {
			if v != nil && !v.deleted {
				pairs = append(pairs, pair{k, v.val})
			}
		}
		sh.mu.RUnlock()
	}
	sort.Slice(pairs, func(i, j int) bool { return pairs[i].key < pairs[j].key })
	_ = binary.Write(&buf, binary.LittleEndian, uint64(len(pairs)))
	for _, p := range pairs {
		_ = binary.Write(&buf, binary.LittleEndian, uint32(len(p.key)))
		_ = binary.Write(&buf, binary.LittleEndian, uint32(len(p.val)))
		buf.WriteString(p.key)
		buf.Write(p.val)
	}
	crc := crc32.ChecksumIEEE(buf.Bytes())
	_ = binary.Write(&buf, binary.LittleEndian, crc)

	tmp := filepath.Join(idx.path, "SNAPSHOT.tmp")
	final := filepath.Join(idx.path, "SNAPSHOT")
	f, err := os.OpenFile(tmp, os.O_CREATE|os.O_TRUNC|os.O_WRONLY, 0o600)
	if err != nil {
		return fmt.Errorf("mvcc: create checkpoint: %w", err)
	}
	if _, err := io.Copy(f, &buf); err != nil {
		_ = f.Close()
		_ = os.Remove(tmp)
		return fmt.Errorf("mvcc: write checkpoint: %w", err)
	}
	if err := f.Sync(); err != nil {
		_ = f.Close()
		_ = os.Remove(tmp)
		return fmt.Errorf("mvcc: sync checkpoint: %w", err)
	}
	if err := f.Close(); err != nil {
		_ = os.Remove(tmp)
		return fmt.Errorf("mvcc: close checkpoint: %w", err)
	}
	if err := os.Rename(tmp, final); err != nil {
		_ = os.Remove(tmp)
		return fmt.Errorf("mvcc: install checkpoint: %w", err)
	}
	// Best effort directory fsync makes the rename durable on filesystems
	// that require it.
	if d, err := os.Open(idx.path); err == nil {
		_ = d.Sync()
		_ = d.Close()
	}
	if err := idx.wal.truncate(); err != nil {
		// The checkpoint rename is already durable. A failed truncate only
		// means the old WAL records remain and will be skipped during replay.
		return err
	}
	return nil
}

// Close stops accepting writes, optionally checkpoints, syncs and closes the
// WAL, and releases the process lock. Existing snapshots remain readable
// because their version chains are immutable.
func (idx *Index) Close() error {
	idx.writeMu.Lock()
	if idx.closed.Swap(true) {
		idx.writeMu.Unlock()
		return nil
	}
	var errs []error
	if idx.wal != nil && idx.opts.CheckpointOnClose && !idx.opts.ReadOnly {
		if err := idx.checkpointLocked(); err != nil {
			errs = append(errs, err)
		}
	}
	if idx.wal != nil {
		if err := idx.wal.sync(); err != nil {
			errs = append(errs, err)
		}
		if err := idx.wal.close(); err != nil {
			errs = append(errs, err)
		}
	}
	idx.writeMu.Unlock()
	if idx.lock != nil {
		if err := idx.lock.Close(); err != nil {
			errs = append(errs, err)
		}
	}
	if len(errs) == 1 {
		return errs[0]
	}
	if len(errs) > 1 {
		return fmt.Errorf("mvcc: close: %v", errs)
	}
	return nil
}
