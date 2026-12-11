package progress

import (
	"encoding/binary"
	"errors"
	"fmt"
	"hash/crc32"
	"io"
	"os"
)

const (
	walMagic0 byte = 'J'
	walMagic1 byte = 'P'
	walMagic2 byte = 'W'
	walMagic3 byte = '1'

	walVersion byte = 1

	recordInterval byte = 1

	walHeaderSize    = 20
	intervalPayload  = 16
	crcSize          = 4
	walFrameSize     = walHeaderSize + intervalPayload + crcSize
	walCRCOffset     = walFrameSize - crcSize
	walPayloadOffset = walHeaderSize
	walStartOffset   = walPayloadOffset
	walEndOffset     = walStartOffset + 8
	walSeqOffset     = 12
	walPayloadLenOff = 8
	walKindOffset    = 5
	walVersionOffset = 4
	walMagicOffset   = 0
)

var (
	// ErrCorruptWAL indicates that a WAL frame failed validation. Recovery
	// uses the contiguous valid prefix and removes the damaged tail.
	ErrCorruptWAL = errors.New("progress: corrupt WAL frame")

	// ErrInvalidRange indicates a report with Start >= End.
	ErrInvalidRange = errors.New("progress: invalid interval")

	// ErrClosed is returned after the store has been closed.
	ErrClosed = errors.New("progress: store is closed")

	// ErrLocked is returned when another process already owns the directory.
	ErrLocked = errors.New("progress: store directory is locked")
)

// RecoveryInfo describes the result of opening and repairing a WAL.
type RecoveryInfo struct {
	Records          uint64
	ValidBytes       int64
	TruncatedBytes   int64
	CorruptFrames    int
	TornTailBytes    int64
	RecoveredFromWAL bool
	UsedSnapshot     bool
	SnapshotSequence uint64
	WALSequence      uint64
}

type walRecord struct {
	seq    uint64
	range_ Range
}

func encodeIntervalFrame(seq uint64, r Range, frame *[walFrameSize]byte) {
	encodeIntervalFrameInto(seq, r, frame[:])
}

func encodeIntervalFrameInto(seq uint64, r Range, b []byte) {
	b[walMagicOffset+0] = walMagic0
	b[walMagicOffset+1] = walMagic1
	b[walMagicOffset+2] = walMagic2
	b[walMagicOffset+3] = walMagic3
	b[walVersionOffset] = walVersion
	b[walKindOffset] = recordInterval
	binary.LittleEndian.PutUint16(b[6:8], 0)
	binary.LittleEndian.PutUint32(b[walPayloadLenOff:walPayloadLenOff+4], intervalPayload)
	binary.LittleEndian.PutUint64(b[walSeqOffset:walSeqOffset+8], seq)
	binary.LittleEndian.PutUint64(b[walStartOffset:walStartOffset+8], uint64(r.Start))
	binary.LittleEndian.PutUint64(b[walEndOffset:walEndOffset+8], uint64(r.End))
	crc := crc32.ChecksumIEEE(b[:walCRCOffset])
	binary.LittleEndian.PutUint32(b[walCRCOffset:walFrameSize], crc)
}

func decodeIntervalFrame(b []byte) (walRecord, error) {
	if len(b) != walFrameSize {
		return walRecord{}, fmt.Errorf("%w: frame length %d", ErrCorruptWAL, len(b))
	}
	if b[0] != walMagic0 || b[1] != walMagic1 || b[2] != walMagic2 || b[3] != walMagic3 {
		return walRecord{}, fmt.Errorf("%w: bad magic", ErrCorruptWAL)
	}
	if b[walVersionOffset] != walVersion {
		return walRecord{}, fmt.Errorf("%w: unsupported version %d", ErrCorruptWAL, b[walVersionOffset])
	}
	if b[walKindOffset] != recordInterval {
		return walRecord{}, fmt.Errorf("%w: unknown record kind %d", ErrCorruptWAL, b[walKindOffset])
	}
	if binary.LittleEndian.Uint32(b[walPayloadLenOff:]) != intervalPayload {
		return walRecord{}, fmt.Errorf("%w: bad payload length", ErrCorruptWAL)
	}
	wantCRC := binary.LittleEndian.Uint32(b[walCRCOffset:])
	gotCRC := crc32.ChecksumIEEE(b[:walCRCOffset])
	if wantCRC != gotCRC {
		return walRecord{}, fmt.Errorf("%w: checksum mismatch", ErrCorruptWAL)
	}

	start := int64(binary.LittleEndian.Uint64(b[walStartOffset:]))
	end := int64(binary.LittleEndian.Uint64(b[walEndOffset:]))
	if start >= end {
		return walRecord{}, fmt.Errorf("%w: non-positive interval [%d,%d)", ErrCorruptWAL, start, end)
	}
	return walRecord{
		seq:    binary.LittleEndian.Uint64(b[walSeqOffset:]),
		range_: Range{Start: start, End: end},
	}, nil
}

// recoverWAL opens (or creates) the WAL, replays its valid prefix into ranges,
// and removes any damaged/torn tail. The returned file is positioned at the
// end of the repaired log and is owned by the returned Store.
func recoverWAL(path string) (*os.File, []Range, RecoveryInfo, error) {
	f, err := os.OpenFile(path, os.O_RDWR|os.O_CREATE, 0o600)
	if err != nil {
		return nil, nil, RecoveryInfo{}, fmt.Errorf("open WAL: %w", err)
	}

	info := RecoveryInfo{RecoveredFromWAL: true}
	var ranges []Range
	var frame [walFrameSize]byte
	var validOffset int64
	var zeroPadding bool

	fileInfo, err := f.Stat()
	if err != nil {
		f.Close()
		return nil, nil, info, fmt.Errorf("stat WAL: %w", err)
	}
	fileSize := fileInfo.Size()

	for {
		n, readErr := io.ReadFull(f, frame[:])
		if readErr == io.EOF {
			break
		}
		if readErr == io.ErrUnexpectedEOF {
			info.TornTailBytes += int64(n)
			break
		}
		if readErr != nil {
			f.Close()
			return nil, nil, info, fmt.Errorf("read WAL: %w", readErr)
		}

		record, decodeErr := decodeIntervalFrame(frame[:])
		if decodeErr != nil {
			// Mmap-backed WAL files are grown in chunks and may contain
			// zero-filled capacity after the logical end. That padding is
			// not corruption and must not be reported as a damaged tail.
			if isZeroBytes(frame[:]) {
				zeroPadding = true
				break
			}
			info.CorruptFrames++
			break
		}

		ranges = insertMerged(ranges, record.range_)
		info.Records++
		validOffset += walFrameSize
		if record.seq > info.WALSequence {
			info.WALSequence = record.seq
		}
	}

	if truncated := fileSize - validOffset; truncated > 0 && !zeroPadding {
		info.TruncatedBytes = truncated
	}
	if info.TruncatedBytes > 0 {
		if err := f.Truncate(validOffset); err != nil {
			f.Close()
			return nil, nil, info, fmt.Errorf("truncate corrupt WAL tail: %w", err)
		}
		if err := f.Sync(); err != nil {
			f.Close()
			return nil, nil, info, fmt.Errorf("sync repaired WAL: %w", err)
		}
	}
	if _, err := f.Seek(validOffset, io.SeekStart); err != nil {
		f.Close()
		return nil, nil, info, fmt.Errorf("seek WAL end: %w", err)
	}
	info.ValidBytes = validOffset
	return f, ranges, info, nil
}

func isZeroBytes(b []byte) bool {
	for _, value := range b {
		if value != 0 {
			return false
		}
	}
	return true
}

func syncDirectory(dir string) error {
	d, err := os.Open(dir)
	if err != nil {
		return err
	}
	defer d.Close()
	return d.Sync()
}
