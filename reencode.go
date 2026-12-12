package tracebatch

import (
	"errors"
	"fmt"
	"io"
)

// Reencode decodes concatenated batches from r and writes canonical batches to
// w without retaining a complete decoded batch. Input may be delivered in any
// byte chunk sizes. The returned Stats counts processed records.
func Reencode(r io.Reader, w io.Writer, options ...Option) (*Stats, error) {
	if r == nil {
		return nil, decodeError(ErrInvalidArgument, CodeInvalidArgument, -1, -1, "reader", "nil reader")
	}
	if w == nil {
		return nil, decodeError(ErrInvalidArgument, CodeInvalidArgument, -1, -1, "writer", "nil writer")
	}

	normalized := normalizeOptions(options)
	decoder := NewDecoder(r, options...)
	encoder := NewEncoder(w, options...)
	stats := &Stats{}

	for {
		reader := decoder.byteReader()
		count, err := readBatchHeader(reader, normalized)
		if errors.Is(err, io.EOF) {
			break
		}
		if err != nil {
			stats.BytesRead = reader.offset
			return stats, err
		}

		header := batchHeaderBytes(count)
		if _, err := encoder.buffered.Write(header[:]); err != nil {
			return stats, fmt.Errorf("tracebatch: write re-encoded header: %w", err)
		}

		var validator *graphValidator
		if normalized.ValidateSemantics {
			validator = newGraphValidator(int(count))
		}

		for index := uint32(0); index < count; index++ {
			span, startOffset, err := decodeSpan(reader, normalized, int(index))
			if err != nil {
				stats.BytesRead = reader.offset
				return stats, err
			}
			if validator != nil {
				if err := validator.observe(int(index), startOffset, span); err != nil {
					stats.BytesRead = reader.offset
					return stats, err
				}
			}
			if err := encoder.EncodeSpan(&span); err != nil {
				stats.BytesRead = reader.offset
				return stats, err
			}
			stats.Spans++
		}

		if err := encoder.Flush(); err != nil {
			return stats, fmt.Errorf("tracebatch: flush re-encoded batch: %w", err)
		}
		stats.Batches++
		stats.BytesRead = reader.offset
	}
	stats.BytesRead = decoder.stream.offset
	return stats, nil
}
