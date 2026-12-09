package rmcp

import (
	"errors"
	"fmt"
	"strings"
)

// ErrMalformed is the base sentinel wrapped by every *ValidationError. Use
// errors.Is(err, rmcp.ErrMalformed) to detect any protocol validation failure.
var ErrMalformed = errors.New("rmcp: malformed RMCP/IPMI datagram")

// ErrorCode is a stable, machine-readable classification of a validation
// failure. Codes are part of the package API and must not be renamed.
type ErrorCode string

const (
	// CodeTruncated means the datagram ended before a required field.
	CodeTruncated ErrorCode = "truncated"
	// CodeBadVersion means the RMCP Version byte is not 0x06.
	CodeBadVersion ErrorCode = "bad_version"
	// CodeBadReserved means a spec-reserved byte or bit is nonzero.
	CodeBadReserved ErrorCode = "bad_reserved_field"
	// CodeBadClassBits means the Message Class byte has reserved bits 6:5 set.
	CodeBadClassBits ErrorCode = "bad_message_class_bits"
	// CodeUnknownClass means the 5-bit class code is not a known class.
	CodeUnknownClass ErrorCode = "unknown_message_class"
	// CodeLengthMismatch means a declared length disagrees with the buffer.
	CodeLengthMismatch ErrorCode = "length_mismatch"
	// CodeOversized means a declared message exceeds Config.MaxMessageSize.
	CodeOversized ErrorCode = "message_too_large"
	// CodeBadASFEnterprise means the ASF IANA Enterprise Number is wrong.
	CodeBadASFEnterprise ErrorCode = "bad_asf_enterprise"
	// CodeBadAuthType means the RMCP+ AuthType/Format byte violates its nibble.
	CodeBadAuthType ErrorCode = "bad_auth_type"
	// CodeBadPayloadType means the 6-bit payload type is not accepted.
	CodeBadPayloadType ErrorCode = "bad_payload_type"
	// CodeFlagContradiction means E/A flag bits conflict with payload kind.
	CodeFlagContradiction ErrorCode = "flag_payload_contradiction"
	// CodeTrailerTruncated means the integrity trailer cannot fit.
	CodeTrailerTruncated ErrorCode = "integrity_trailer_truncated"
	// CodePadOverflow means a declared Pad Length runs past the payload.
	CodePadOverflow ErrorCode = "integrity_pad_overflow"
	// CodePadClosure means padding does not close the 4-byte alignment.
	CodePadClosure ErrorCode = "integrity_pad_closure"
	// CodeBadPadByte means an integrity pad byte is not the mandated 0xFF.
	CodeBadPadByte ErrorCode = "bad_integrity_pad_byte"
	// CodeBadNextHeader means the trailer Next Header value is unexpected.
	CodeBadNextHeader ErrorCode = "bad_next_header"
	// CodeUnresolvedTrailer means no standard tag length closes the trailer.
	CodeUnresolvedTrailer ErrorCode = "unresolved_integrity_trailer"
	// CodeConfAlignment means the encrypted region is not block aligned.
	CodeConfAlignment ErrorCode = "confidentiality_alignment"
	// CodeConfPadLength means a decrypted Confidentiality Pad Length is illegal.
	CodeConfPadLength ErrorCode = "confidentiality_pad_length"
	// CodeInvalidOption means a Config/Builder argument is invalid.
	CodeInvalidOption ErrorCode = "invalid_argument"
	// CodeUnsupported means the requested framing is not handled by this package.
	CodeUnsupported ErrorCode = "unsupported"
)

// ValidationError describes a single structural validation failure with the
// byte offset where it was detected. All parser failures are returned as
// *ValidationError (or wrap one); the parser never panics on bad input.
type ValidationError struct {
	// Code classifies the failure.
	Code ErrorCode
	// Offset is the zero-based datagram offset of the offending field, or -1.
	Offset int
	// Field is the protocol field name, when known.
	Field string
	// Value is the observed numeric value, when relevant.
	Value uint64
	// Limit is the expected bound or reference value, when relevant.
	Limit uint64
	// Detail is a human-readable explanation.
	Detail string
}

// Error implements error.
func (e *ValidationError) Error() string {
	var b strings.Builder
	b.WriteString("rmcp: ")
	b.WriteString(string(e.Code))
	if e.Field != "" {
		fmt.Fprintf(&b, " field %q", e.Field)
	}
	if e.Offset >= 0 {
		fmt.Fprintf(&b, " at offset %d", e.Offset)
	}
	if e.Detail != "" {
		b.WriteString(": ")
		b.WriteString(e.Detail)
	}
	if e.Value != 0 || e.Limit != 0 {
		fmt.Fprintf(&b, " (observed=0x%x, expected/limit=0x%x)", e.Value, e.Limit)
	}
	return b.String()
}

// Unwrap makes every validation error match ErrMalformed via errors.Is.
func (e *ValidationError) Unwrap() error { return ErrMalformed }

func newError(code ErrorCode, offset int, field, detail string) *ValidationError {
	return &ValidationError{Code: code, Offset: offset, Field: field, Detail: detail}
}

// CodeOf returns the ErrorCode carried by err, or "" if err is not a
// *ValidationError (including wrapped ones).
func CodeOf(err error) ErrorCode {
	var ve *ValidationError
	if errors.As(err, &ve) {
		return ve.Code
	}
	return ""
}

// IsValidation reports whether err is (or wraps) a *ValidationError.
func IsValidation(err error) bool {
	var ve *ValidationError
	return errors.As(err, &ve)
}
