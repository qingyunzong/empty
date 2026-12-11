package dedup

import (
	"bufio"
	"encoding/binary"
	"errors"
	"fmt"
	"hash/crc32"
	"io"
	"os"
	"path/filepath"
)

const (
	snapshotMagic = "PSDSNAP1"
	snapshotHead  = 8 + 8 + 8
)

type snapshotEntry struct {
	key       string
	expiresAt int64
}

type snapshotData struct {
	seq     uint64
	entries []snapshotEntry
}

func snapshotPath(dir string) string     { return filepath.Join(dir, "ledger.snapshot") }
func snapshotPrevPath(dir string) string { return filepath.Join(dir, "ledger.snapshot.prev") }
func snapshotTempPath(dir string) string { return filepath.Join(dir, "ledger.snapshot.tmp") }

func writeSnapshot(dir string, seq uint64, entries []snapshotEntry, mode os.FileMode) error {
	tmp := snapshotTempPath(dir)
	f, err := os.OpenFile(tmp, os.O_CREATE|os.O_TRUNC|os.O_WRONLY, mode)
	if err != nil {
		return fmt.Errorf("dedup: create snapshot: %w", err)
	}
	ok := false
	defer func() {
		if !ok {
			f.Close()
		}
	}()

	bw := bufio.NewWriterSize(f, 256<<10)
	h := crc32.New(castagnoli)
	out := io.MultiWriter(bw, h)
	var head [snapshotHead]byte
	copy(head[0:8], snapshotMagic)
	binary.LittleEndian.PutUint64(head[8:16], seq)
	binary.LittleEndian.PutUint64(head[16:24], uint64(len(entries)))
	if _, err := out.Write(head[:]); err != nil {
		return fmt.Errorf("dedup: write snapshot header: %w", err)
	}

	var small [12]byte
	for i := range entries {
		binary.LittleEndian.PutUint32(small[0:4], uint32(len(entries[i].key)))
		binary.LittleEndian.PutUint64(small[4:12], uint64(entries[i].expiresAt))
		if _, err := out.Write(small[:]); err != nil {
			return fmt.Errorf("dedup: write snapshot entry: %w", err)
		}
		if _, err := io.WriteString(out, entries[i].key); err != nil {
			return fmt.Errorf("dedup: write snapshot key: %w", err)
		}
	}
	if err := bw.Flush(); err != nil {
		return fmt.Errorf("dedup: flush snapshot: %w", err)
	}
	var trailer [4]byte
	binary.LittleEndian.PutUint32(trailer[:], h.Sum32())
	if err := writeFullAt(f, trailer[:], int64(snapshotHead+snapshotBodySize(entries))); err != nil {
		return fmt.Errorf("dedup: write snapshot checksum: %w", err)
	}
	if err := f.Sync(); err != nil {
		return fmt.Errorf("dedup: sync snapshot: %w", err)
	}
	if err := f.Close(); err != nil {
		return fmt.Errorf("dedup: close snapshot: %w", err)
	}
	ok = true

	current := snapshotPath(dir)
	prev := snapshotPrevPath(dir)
	if exists, err := fileExists(current); err != nil {
		return err
	} else if exists {
		_ = os.Remove(prev)
		if err := os.Rename(current, prev); err != nil {
			return fmt.Errorf("dedup: rotate snapshot: %w", err)
		}
		if err := syncDir(dir); err != nil {
			return fmt.Errorf("dedup: sync rotated snapshot: %w", err)
		}
	}
	if err := os.Rename(tmp, current); err != nil {
		return fmt.Errorf("dedup: install snapshot: %w", err)
	}
	if err := syncDir(dir); err != nil {
		return fmt.Errorf("dedup: sync snapshot directory: %w", err)
	}
	return nil
}

func snapshotBodySize(entries []snapshotEntry) int64 {
	var n int64
	for i := range entries {
		n += 12 + int64(len(entries[i].key))
	}
	return n
}

func readSnapshot(path string) (*snapshotData, error) {
	data, err := os.ReadFile(path)
	if err != nil {
		if errors.Is(err, os.ErrNotExist) {
			return nil, nil
		}
		return nil, err
	}
	if len(data) < snapshotHead+4 {
		return nil, fmt.Errorf("%w: short snapshot", ErrCorruptSnapshot)
	}
	if string(data[0:8]) != snapshotMagic {
		return nil, fmt.Errorf("%w: bad magic", ErrCorruptSnapshot)
	}
	want := binary.LittleEndian.Uint32(data[len(data)-4:])
	if crc32.Checksum(data[:len(data)-4], castagnoli) != want {
		return nil, fmt.Errorf("%w: checksum mismatch", ErrCorruptSnapshot)
	}
	seq := binary.LittleEndian.Uint64(data[8:16])
	count := binary.LittleEndian.Uint64(data[16:24])
	if count > uint64(len(data))/12 {
		return nil, fmt.Errorf("%w: impossible entry count", ErrCorruptSnapshot)
	}

	entries := make([]snapshotEntry, 0, int(count))
	body := data[snapshotHead : len(data)-4]
	off := 0
	for i := uint64(0); i < count; i++ {
		if off+12 > len(body) {
			return nil, fmt.Errorf("%w: truncated entry", ErrCorruptSnapshot)
		}
		keyLen := int(binary.LittleEndian.Uint32(body[off : off+4]))
		expiresAt := int64(binary.LittleEndian.Uint64(body[off+4 : off+12]))
		off += 12
		if keyLen < 0 || off+keyLen > len(body) {
			return nil, fmt.Errorf("%w: invalid key length", ErrCorruptSnapshot)
		}
		entries = append(entries, snapshotEntry{
			key:       string(body[off : off+keyLen]),
			expiresAt: expiresAt,
		})
		off += keyLen
	}
	if off != len(body) {
		return nil, fmt.Errorf("%w: trailing snapshot data", ErrCorruptSnapshot)
	}
	return &snapshotData{seq: seq, entries: entries}, nil
}

func loadBestSnapshot(dir string) (*snapshotData, bool, error) {
	current, curErr := readSnapshot(snapshotPath(dir))
	if curErr == nil && current != nil {
		return current, false, nil
	}
	prev, prevErr := readSnapshot(snapshotPrevPath(dir))
	if prevErr == nil && prev != nil {
		return prev, true, nil
	}
	if curErr == nil && prevErr == nil {
		return &snapshotData{}, false, nil
	}
	if curErr == nil {
		curErr = ErrCorruptSnapshot
	}
	if prevErr == nil {
		prevErr = ErrCorruptSnapshot
	}
	return nil, false, errors.Join(curErr, prevErr)
}
