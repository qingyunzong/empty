package nsqcodec

import (
	"bytes"
	"errors"
	"io"
)

// IsFatalError reports whether err terminates the stream and no further
// records can be decoded (bad magic, oversized/impossible length, line too
// long, truncated input or a reader failure). Semantic payload violations
// (MPUB bounds/count, MESSAGE layout, bad MessageID, unknown frame type,
// empty line) are non-fatal: the outer framing stays aligned and decoding
// continues with the next record.
func IsFatalError(err error) bool {
	if err == nil {
		return false
	}
	if errors.Is(err, io.ErrUnexpectedEOF) {
		return true
	}
	fatalSentinels := []error{
		ErrBadMagic,
		ErrFrameTooLarge,
		ErrFrameLength,
		ErrLineTooLong,
	}
	for _, sentinel := range fatalSentinels {
		if errors.Is(err, sentinel) {
			return true
		}
	}
	return false
}

// DecodeAll decodes every record from data using cfg and returns
// independent Record clones that are safe to retain after the call.
//
// Semantic per-record violations are attached to the returned records as
// Record.Err and decoding continues. A fatal framing error stops decoding;
// the records decoded before it are returned together with the error.
//
// For streaming proxy hot paths prefer NewDecoder/Stream, which use
// zero-copy reused records and avoid per-record copies.
func DecodeAll(data []byte, cfg Config) ([]*Record, error) {
	dec := NewDecoder(bytes.NewReader(data), cfg)
	records := make([]*Record, 0, 16)
	for {
		rec, err := dec.Next()
		if errors.Is(err, io.EOF) {
			return records, nil
		}
		if rec != nil {
			records = append(records, rec.Clone())
		}
		if err != nil && IsFatalError(err) {
			return records, err
		}
	}
}
