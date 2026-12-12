package configstore

import (
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
)

const walFileName = "wal.log"
const compactTempName = "wal.compact.tmp"
const lockFileName = "LOCK"

func openWAL(path string) (*os.File, error) {
	return os.OpenFile(path, os.O_RDWR|os.O_CREATE|os.O_APPEND, 0o600)
}

func appendFrame(wal *os.File, frame []byte) error {
	pending := frame
	for len(pending) > 0 {
		written, err := wal.Write(pending)
		if err != nil {
			return err
		}
		if written <= 0 {
			return io.ErrShortWrite
		}
		pending = pending[written:]
	}
	return wal.Sync()
}

// scanWAL replays every complete checksum-valid frame. A torn or corrupt tail
// is truncated so restart starts at the last committed boundary.
func scanWAL(wal *os.File) ([]*Record, int64, error) {
	if _, err := wal.Seek(0, io.SeekStart); err != nil {
		return nil, 0, err
	}

	records := make([]*Record, 0, 64)
	var offset int64
	for {
		recordStart := offset
		frame, payload, err := readFrame(wal)
		if errors.Is(err, io.EOF) {
			return records, offset, nil
		}
		if err != nil {
			if truncateErr := wal.Truncate(recordStart); truncateErr != nil {
				return records, recordStart, fmt.Errorf("truncate invalid WAL tail: %w", truncateErr)
			}
			if syncErr := wal.Sync(); syncErr != nil {
				return records, recordStart, fmt.Errorf("sync truncated WAL: %w", syncErr)
			}
			return records, recordStart, nil
		}

		offset += int64(len(frame))
		record, decodeErr := decodePayload(payload)
		if decodeErr != nil {
			if truncateErr := wal.Truncate(recordStart); truncateErr != nil {
				return records, recordStart, fmt.Errorf("truncate undecodable WAL tail: %w", truncateErr)
			}
			if syncErr := wal.Sync(); syncErr != nil {
				return records, recordStart, fmt.Errorf("sync truncated WAL: %w", syncErr)
			}
			return records, recordStart, nil
		}
		record.Frame = frame
		records = append(records, record)
	}
}

func syncDirectory(dir string) error {
	directory, err := os.Open(dir)
	if err != nil {
		return err
	}
	defer directory.Close()
	return directory.Sync()
}

func removeStaleCompactTemp(dir string) {
	_ = os.Remove(filepath.Join(dir, compactTempName))
}

func isNotExist(err error) bool {
	return errors.Is(err, os.ErrNotExist)
}
