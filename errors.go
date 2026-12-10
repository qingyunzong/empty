package binlog

import (
	"errors"
	"fmt"
)

var (
	// ErrShortHeader means fewer than 19 bytes are available for a common
	// event header.
	ErrShortHeader = errors.New("binlog: short event header")
	// ErrEventSize means event_size is smaller than the common header or
	// larger than the configured limit.
	ErrEventSize = errors.New("binlog: invalid event size")
	// ErrNextPosition means the next_position field cannot describe a frame
	// of the declared size.
	ErrNextPosition = errors.New("binlog: event size conflicts with next_position")
	// ErrPositionGap means strict position validation found a discontinuity.
	ErrPositionGap = errors.New("binlog: next_position discontinuity")
	// ErrTruncated means a declared field extends past the event boundary.
	ErrTruncated = errors.New("binlog: truncated event body")
	// ErrFormatDescription covers malformed Format_description_event data.
	ErrFormatDescription = errors.New("binlog: malformed format description event")
	// ErrPostHeaderTable means an event type has no valid entry in the
	// Format_description_event post-header length table.
	ErrPostHeaderTable = errors.New("binlog: post-header length table out of bounds")
	// ErrTableMap covers malformed Table_map_event data.
	ErrTableMap = errors.New("binlog: malformed table map event")
	// ErrColumnMetadata means table-map column metadata does not close
	// exactly at the declared metadata boundary.
	ErrColumnMetadata = errors.New("binlog: column metadata length mismatch")
	// ErrUnsupportedType means a column type cannot be decoded safely.
	ErrUnsupportedType = errors.New("binlog: unsupported column type")
	// ErrRows covers malformed row events.
	ErrRows = errors.New("binlog: malformed rows event")
	// ErrNullBitmap means a row null bitmap is incomplete or has invalid
	// trailing bits.
	ErrNullBitmap = errors.New("binlog: null bitmap length mismatch")
	// ErrMissingTableMap means a rows event references a table that has not
	// been announced by a table-map event.
	ErrMissingTableMap = errors.New("binlog: missing table map event")
	// ErrChecksum means the CRC-32 trailer does not match the event bytes.
	ErrChecksum = errors.New("binlog: checksum mismatch")
	// ErrChecksumMissing means checksum verification was required but the
	// event has no CRC-32 trailer.
	ErrChecksumMissing = errors.New("binlog: required checksum missing")
)

// DecodeError attaches stream and event context to a decoding failure.
type DecodeError struct {
	Offset    int64
	EventType EventType
	Size      uint32
	Op        string
	Err       error
}

func (e *DecodeError) Error() string {
	if e == nil {
		return "<nil>"
	}
	if e.Op == "" {
		return fmt.Sprintf("binlog: offset %d type %s size %d: %v",
			e.Offset, e.EventType, e.Size, e.Err)
	}
	return fmt.Sprintf("binlog: offset %d type %s size %d: %s: %v",
		e.Offset, e.EventType, e.Size, e.Op, e.Err)
}

func (e *DecodeError) Unwrap() error {
	if e == nil {
		return nil
	}
	return e.Err
}
