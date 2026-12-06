package diskbuffer

import (
	"errors"
	"fmt"
	"io"
	"os"
)

type segmentState struct {
	ID             uint64
	Path           string
	Size           int64
	FirstRecordID  uint64
	LastRecordID   uint64
	RecordCount    uint64
	Sealed         bool
	TailOffset     int64
	TruncatedBytes int64
	CorruptFrames  uint64
}

// recoverDataFile validates one segment and removes an incomplete or CRC-bad
// tail. Every complete frame before the damaged tail remains available for
// replay. The file is opened read-write because recovery may truncate it.
func recoverDataFile(path string, fileID uint64) (*segmentState, error) {
	file, err := os.OpenFile(path, os.O_RDWR, 0o644)
	if err != nil {
		return nil, fmt.Errorf("open data segment %s: %w", path, err)
	}
	defer file.Close()

	info, err := file.Stat()
	if err != nil {
		return nil, fmt.Errorf("stat data segment %s: %w", path, err)
	}
	originalSize := info.Size()
	segment := &segmentState{ID: fileID, Path: path, Size: originalSize}

	var offset int64
	truncateTail := func(reason error) error {
		if err := file.Truncate(offset); err != nil {
			return fmt.Errorf("truncate %s at %d: %w", path, offset, err)
		}
		if err := file.Sync(); err != nil {
			return fmt.Errorf("sync truncated %s: %w", path, err)
		}
		segment.TruncatedBytes += originalSize - offset
		if reason != nil {
			segment.CorruptFrames++
		}
		segment.Size = offset
		return nil
	}

	for {
		var headerBuffer [RecordHeaderSize]byte
		headerCount, readErr := io.ReadFull(file, headerBuffer[:])
		if readErr == io.EOF && headerCount == 0 {
			break
		}
		if readErr != nil {
			// A partial header is a half-written tail record.
			if errors.Is(readErr, io.ErrUnexpectedEOF) || errors.Is(readErr, io.EOF) {
				if err := truncateTail(nil); err != nil {
					return nil, err
				}
				break
			}
			return nil, fmt.Errorf("read record header in %s at %d: %w", path, offset, readErr)
		}

		header, err := decodeFrameHeader(headerBuffer[:])
		if err != nil {
			if truncateErr := truncateTail(err); truncateErr != nil {
				return nil, truncateErr
			}
			break
		}

		frameEnd := offset + RecordHeaderSize + int64(header.PayloadLen)
		if frameEnd > originalSize {
			if err := truncateTail(ErrShortFrame); err != nil {
				return nil, err
			}
			break
		}

		payload := make([]byte, header.PayloadLen)
		if _, err := io.ReadFull(file, payload); err != nil {
			if errors.Is(err, io.ErrUnexpectedEOF) || errors.Is(err, io.EOF) {
				if truncateErr := truncateTail(nil); truncateErr != nil {
					return nil, truncateErr
				}
				break
			}
			return nil, fmt.Errorf("read record payload in %s: %w", path, err)
		}
		if err := verifyPayloadCRC(payload, header.PayloadCRC); err != nil {
			if truncateErr := truncateTail(err); truncateErr != nil {
				return nil, truncateErr
			}
			break
		}

		offset = frameEnd
		if header.Magic == TailMagic {
			segment.Sealed = true
			segment.TailOffset = offset - RecordHeaderSize - int64(header.PayloadLen)
			// Continue so bytes after a valid marker are also treated as tail.
			continue
		}

		if segment.RecordCount == 0 {
			segment.FirstRecordID = header.RecordID
		}
		segment.LastRecordID = header.RecordID
		segment.RecordCount++
	}

	segment.Size = offset
	return segment, nil
}
