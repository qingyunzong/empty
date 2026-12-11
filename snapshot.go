package progress

import (
	"encoding/binary"
	"errors"
	"fmt"
	"hash/crc32"
	"os"
	"path/filepath"
)

const (
	snapshotMagic0 byte = 'J'
	snapshotMagic1 byte = 'P'
	snapshotMagic2 byte = 'S'
	snapshotMagic3 byte = '1'

	snapshotVersion byte = 1

	snapshotHeaderSize  = 28
	snapshotCRCOffset   = 24
	snapshotSeqOffset   = 8
	snapshotCountOffset = 16

	snapshotFileName = "progress.snapshot"
	snapshotTempName = "progress.snapshot.tmp"
)

type snapshotData struct {
	seq    uint64
	ranges []Range
}

func encodeSnapshot(seq uint64, ranges []Range) []byte {
	data := make([]byte, snapshotHeaderSize+len(ranges)*16)
	data[0] = snapshotMagic0
	data[1] = snapshotMagic1
	data[2] = snapshotMagic2
	data[3] = snapshotMagic3
	data[4] = snapshotVersion
	data[5] = 0
	binary.LittleEndian.PutUint16(data[6:8], 0)
	binary.LittleEndian.PutUint64(data[snapshotSeqOffset:snapshotSeqOffset+8], seq)
	binary.LittleEndian.PutUint32(data[snapshotCountOffset:snapshotCountOffset+4], uint32(len(ranges)))
	binary.LittleEndian.PutUint32(data[20:24], 0)

	offset := snapshotHeaderSize
	for _, r := range ranges {
		binary.LittleEndian.PutUint64(data[offset:offset+8], uint64(r.Start))
		binary.LittleEndian.PutUint64(data[offset+8:offset+16], uint64(r.End))
		offset += 16
	}

	hash := crc32.NewIEEE()
	_, _ = hash.Write(data[:snapshotCRCOffset])
	_, _ = hash.Write(data[snapshotHeaderSize:])
	binary.LittleEndian.PutUint32(data[snapshotCRCOffset:snapshotHeaderSize], hash.Sum32())
	return data
}

func decodeSnapshot(data []byte) (snapshotData, error) {
	if len(data) < snapshotHeaderSize {
		return snapshotData{}, fmt.Errorf("%w: snapshot too short", ErrCorruptWAL)
	}
	if data[0] != snapshotMagic0 || data[1] != snapshotMagic1 || data[2] != snapshotMagic2 || data[3] != snapshotMagic3 {
		return snapshotData{}, fmt.Errorf("%w: bad snapshot magic", ErrCorruptWAL)
	}
	if data[4] != snapshotVersion {
		return snapshotData{}, fmt.Errorf("%w: unsupported snapshot version", ErrCorruptWAL)
	}

	count := int(binary.LittleEndian.Uint32(data[snapshotCountOffset:]))
	expected := snapshotHeaderSize + count*16
	if count < 0 || len(data) != expected {
		return snapshotData{}, fmt.Errorf("%w: snapshot length mismatch", ErrCorruptWAL)
	}

	wantCRC := binary.LittleEndian.Uint32(data[snapshotCRCOffset:])
	hash := crc32.NewIEEE()
	_, _ = hash.Write(data[:snapshotCRCOffset])
	_, _ = hash.Write(data[snapshotHeaderSize:])
	if hash.Sum32() != wantCRC {
		return snapshotData{}, fmt.Errorf("%w: snapshot checksum mismatch", ErrCorruptWAL)
	}

	ranges := make([]Range, 0, count)
	offset := snapshotHeaderSize
	for i := 0; i < count; i++ {
		start := int64(binary.LittleEndian.Uint64(data[offset : offset+8]))
		end := int64(binary.LittleEndian.Uint64(data[offset+8 : offset+16]))
		if start >= end {
			return snapshotData{}, fmt.Errorf("%w: invalid snapshot interval", ErrCorruptWAL)
		}
		ranges = append(ranges, Range{Start: start, End: end})
		offset += 16
	}

	return snapshotData{
		seq:    binary.LittleEndian.Uint64(data[snapshotSeqOffset:]),
		ranges: NormalizeRanges(ranges),
	}, nil
}

func loadSnapshot(path string) (snapshotData, bool, error) {
	data, err := os.ReadFile(path)
	if errors.Is(err, os.ErrNotExist) {
		return snapshotData{}, false, nil
	}
	if err != nil {
		return snapshotData{}, false, fmt.Errorf("read snapshot: %w", err)
	}
	snap, err := decodeSnapshot(data)
	if err != nil {
		return snapshotData{}, false, err
	}
	return snap, true, nil
}

// writeSnapshotAtomic durably replaces the snapshot file. The caller must hold
// the Store state lock so the captured sequence and ranges are consistent.
func writeSnapshotAtomic(dir string, seq uint64, ranges []Range) error {
	finalPath := filepath.Join(dir, snapshotFileName)
	tempPath := filepath.Join(dir, snapshotTempName)

	f, err := os.OpenFile(tempPath, os.O_RDWR|os.O_CREATE|os.O_TRUNC, 0o600)
	if err != nil {
		return fmt.Errorf("create snapshot temp: %w", err)
	}

	data := encodeSnapshot(seq, ranges)
	if _, err := f.Write(data); err != nil {
		_ = f.Close()
		return fmt.Errorf("write snapshot: %w", err)
	}
	if err := f.Sync(); err != nil {
		_ = f.Close()
		return fmt.Errorf("sync snapshot: %w", err)
	}
	if err := f.Close(); err != nil {
		return fmt.Errorf("close snapshot: %w", err)
	}
	if err := os.Rename(tempPath, finalPath); err != nil {
		return fmt.Errorf("replace snapshot: %w", err)
	}
	if err := syncDirectory(dir); err != nil {
		return fmt.Errorf("sync snapshot directory: %w", err)
	}
	return nil
}
