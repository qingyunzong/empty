package tsrange

import (
	"errors"
	"fmt"
	"io"
	"os"
)

// RecoveryReport describes the result of validating and repairing a log.
type RecoveryReport struct {
	ValidRecords   uint64
	ValidBytes     int64
	PayloadBytes   int64
	TruncatedBytes int64
	CorruptOffset  int64
	LastTimestamp  int64
	Ordered        bool
	Reason         string
}

func readAtFull(reader io.ReaderAt, destination []byte, offset int64) (int, error) {
	total := 0
	for len(destination) > 0 {
		readCount, err := reader.ReadAt(destination, offset)
		total += readCount
		if readCount > 0 {
			destination = destination[readCount:]
			offset += int64(readCount)
		}
		if err != nil {
			return total, err
		}
		if readCount == 0 {
			return total, io.ErrNoProgress
		}
	}
	return total, nil
}

func isTailReadError(err error) bool {
	return errors.Is(err, io.EOF) || errors.Is(err, io.ErrUnexpectedEOF)
}

// scanLog validates frames from offset zero and stops at the first incomplete
// or invalid frame. The returned ValidBytes is the safe truncation point: the
// end of the last fully validated frame.
func scanLog(file *os.File, fileSize int64, checkpointRecords int) (RecoveryReport, []IndexEntry, error) {
	report := RecoveryReport{Ordered: true}

	minimumFrameSize := int64(headerSize + minPayloadSize + crcSize)
	estimatedEntries := int(fileSize / (minimumFrameSize * int64(checkpointRecords)))
	if estimatedEntries < 1 {
		estimatedEntries = 1
	}
	entries := make([]IndexEntry, 0, estimatedEntries)

	headerBuffer := make([]byte, headerSize)
	bodyBuffer := make([]byte, maxPayloadSize+crcSize)

	offset := int64(0)
	var recordCount uint64
	havePreviousTimestamp := false
	previousTimestamp := int64(0)

	for offset < fileSize {
		frameStart := offset

		if _, err := readAtFull(file, headerBuffer, offset); err != nil {
			report.CorruptOffset = frameStart
			report.Reason = "truncated frame header"
			if isTailReadError(err) {
				break
			}
			return report, entries, fmt.Errorf("read frame header at %d: %w", frameStart, err)
		}

		header, err := parseFrameHeader(headerBuffer)
		if err != nil {
			report.CorruptOffset = frameStart
			report.Reason = err.Error()
			break
		}
		if err := verifyHeaderChecksum(headerBuffer); err != nil {
			report.CorruptOffset = frameStart
			report.Reason = err.Error()
			break
		}

		payloadLength := header.PayloadLength
		frameTotalLength := frameLength(payloadLength)
		if frameStart+int64(frameTotalLength) > fileSize {
			report.CorruptOffset = frameStart
			report.Reason = "truncated frame body"
			break
		}

		bodyLength := payloadLength + crcSize
		if _, err := readAtFull(file, bodyBuffer[:bodyLength], frameStart+headerSize); err != nil {
			report.CorruptOffset = frameStart
			report.Reason = "truncated frame body"
			if isTailReadError(err) {
				break
			}
			return report, entries, fmt.Errorf("read frame body at %d: %w", frameStart, err)
		}

		payload := bodyBuffer[:payloadLength]
		footer := bodyBuffer[payloadLength : payloadLength+crcSize]
		if err := verifyFrameChecksum(headerBuffer, payload, footer); err != nil {
			report.CorruptOffset = frameStart
			report.Reason = err.Error()
			break
		}

		if havePreviousTimestamp && header.Timestamp < previousTimestamp {
			report.Ordered = false
		}
		previousTimestamp = header.Timestamp
		havePreviousTimestamp = true
		report.LastTimestamp = header.Timestamp

		recordCount++
		report.ValidRecords = recordCount
		report.ValidBytes = frameStart + int64(frameTotalLength)
		report.PayloadBytes += int64(payloadLength)

		if (recordCount-1)%uint64(checkpointRecords) == 0 {
			entries = append(entries, IndexEntry{
				Timestamp: header.Timestamp,
				Offset:    frameStart,
			})
		}

		offset = report.ValidBytes
	}

	report.TruncatedBytes = fileSize - report.ValidBytes
	if report.TruncatedBytes > 0 && report.Reason == "" {
		report.Reason = "unexpected end of log"
	}
	return report, entries, nil
}
