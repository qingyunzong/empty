package bmp

import (
	"errors"
	"fmt"
)

// ErrorCode identifies the stable rejection class returned by the codec.
type ErrorCode string

const (
	ErrInvalidVersion              ErrorCode = "invalid_version"
	ErrInvalidMessageType          ErrorCode = "invalid_message_type"
	ErrShortCommonHeader           ErrorCode = "short_common_header"
	ErrInvalidMessageLength        ErrorCode = "invalid_message_length"
	ErrFrameTooLarge               ErrorCode = "frame_too_large"
	ErrTruncatedFrame              ErrorCode = "truncated_frame"
	ErrPeerHeaderTruncated         ErrorCode = "peer_header_truncated"
	ErrPeerHeaderLength            ErrorCode = "peer_header_length_mismatch"
	ErrTLVHeaderTruncated          ErrorCode = "tlv_header_truncated"
	ErrTLVLengthOutOfBounds        ErrorCode = "tlv_length_out_of_bounds"
	ErrStatisticsCountOutOfBounds  ErrorCode = "statistics_count_out_of_bounds"
	ErrStatisticsLengthOutOfBounds ErrorCode = "statistics_length_out_of_bounds"
	ErrTrailingBytes               ErrorCode = "trailing_bytes"
	ErrNilMessage                  ErrorCode = "nil_message"
	ErrInvalidEncode               ErrorCode = "invalid_encode"
)

// DecodeError describes a deterministic BMP framing or structure rejection.
//
// Offset is the absolute stream offset of the field that violated the format.
// For ParseMessage and ParseFirst it is relative to the supplied byte slice.
// FrameOffset is the start of the containing BMP common header.
type DecodeError struct {
	Code        ErrorCode
	Offset      int64
	FrameOffset int64
	Detail      string
}

func (e *DecodeError) Error() string {
	if e.Detail == "" {
		return fmt.Sprintf("bmp: %s at offset %d", e.Code, e.Offset)
	}
	return fmt.Sprintf("bmp: %s at offset %d: %s", e.Code, e.Offset, e.Detail)
}

func decodeError(code ErrorCode, offset, frameOffset int64, detail string) *DecodeError {
	return &DecodeError{Code: code, Offset: offset, FrameOffset: frameOffset, Detail: detail}
}

func frameDecodeError(code ErrorCode, frameOffset int64, detail string) *DecodeError {
	return decodeError(code, frameOffset, frameOffset, detail)
}

// AsDecodeError returns the *DecodeError contained in err, if any.
func AsDecodeError(err error) (*DecodeError, bool) {
	var target *DecodeError
	if err == nil {
		return nil, false
	}
	if errors.As(err, &target) {
		return target, true
	}
	return nil, false
}
