package tracebatch

import (
	"errors"
	"fmt"
	"strings"
)

// Protocol constants are part of the on-disk wire format.
const (
	// Magic identifies a trace batch stream.
	Magic0 byte = 'T'
	Magic1 byte = 'R'
	Magic2 byte = 'B'
	Magic3 byte = '1'

	// ProtocolVersion is the only supported wire version.
	ProtocolVersion byte = 1

	batchHeaderSize = 10
	spanHeaderSize  = 56
)

// Secure defaults. Every declared length is checked before allocation.
const (
	DefaultMaxSpans                = 1_000_000
	DefaultMaxNameLength           = 64 << 10
	DefaultMaxAttributeKeyLength   = 64 << 10
	DefaultMaxAttributeValueLength = 1 << 20
	DefaultMaxAttributesPerSpan    = 128
	DefaultMaxSpanPayloadBytes     = 2 << 20
	DefaultReadBufferSize          = 64 << 10
)

// SpanID is the 8-byte trace span identifier in little-endian wire order.
type SpanID uint64

// TraceID is the 16-byte trace identifier.
type TraceID [16]byte

// ValueType identifies the encoded attribute value type.
type ValueType uint8

const (
	ValueUnspecified ValueType = 0
	ValueString      ValueType = 1
	ValueInt64       ValueType = 2
	ValueFloat64     ValueType = 3
	ValueBool        ValueType = 4
	ValueBytes       ValueType = 5
)

// Value is a typed attribute value.
type Value struct {
	Type    ValueType
	String  string
	Int64   int64
	Float64 float64
	Bool    bool
	Bytes   []byte
}

// Attribute is one key/value pair attached to a span.
type Attribute struct {
	Key   string
	Value Value
}

// Span is one decoded trace span. Timestamps are unsigned Unix nanoseconds.
type Span struct {
	TraceID      TraceID
	SpanID       SpanID
	ParentSpanID SpanID
	StartTime    uint64
	EndTime      uint64
	Name         string
	Attributes   []Attribute
}

// Batch is a decoded batch containing zero or more spans.
type Batch struct {
	Spans []Span
}

// Stats contains streaming codec counters.
type Stats struct {
	Batches   uint64
	Spans     uint64
	BytesRead int64
}

// ErrorCode is a stable machine-readable failure classification.
type ErrorCode string

const (
	CodeTruncated           ErrorCode = "truncated"
	CodeInvalidMagic        ErrorCode = "invalid_magic"
	CodeUnsupportedVersion  ErrorCode = "unsupported_version"
	CodeInvalidFlags        ErrorCode = "invalid_flags"
	CodeInvalidEncoding     ErrorCode = "invalid_encoding"
	CodeLengthOutOfRange    ErrorCode = "length_out_of_range"
	CodeSpanCountTooLarge   ErrorCode = "span_count_too_large"
	CodeFieldTooLong        ErrorCode = "field_too_long"
	CodeAttributeCountLarge ErrorCode = "attribute_count_too_large"
	CodeTrailingData        ErrorCode = "trailing_data"
	CodeDuplicateSpanID     ErrorCode = "duplicate_span_id"
	CodeParentCycle         ErrorCode = "parent_cycle"
	CodeTimestampInversion  ErrorCode = "timestamp_inversion"
	CodeReadFailed          ErrorCode = "read_failed"
	CodeInvalidArgument     ErrorCode = "invalid_argument"
)

// Sentinel errors allow callers to classify failures with errors.Is.
var (
	ErrTruncated           = errors.New("tracebatch: truncated stream")
	ErrInvalidMagic        = errors.New("tracebatch: bad magic")
	ErrUnsupportedVersion  = errors.New("tracebatch: unsupported protocol version")
	ErrInvalidFlags        = errors.New("tracebatch: unsupported flags")
	ErrInvalidEncoding     = errors.New("tracebatch: invalid encoding")
	ErrLengthOutOfRange    = errors.New("tracebatch: length out of range")
	ErrSpanCountTooLarge   = errors.New("tracebatch: span count exceeds limit")
	ErrFieldTooLong        = errors.New("tracebatch: field exceeds length limit")
	ErrAttributeCountLarge = errors.New("tracebatch: attribute count exceeds limit")
	ErrTrailingData        = errors.New("tracebatch: trailing bytes after batch")
	ErrDuplicateSpanID     = errors.New("tracebatch: duplicate span identifier")
	ErrParentCycle         = errors.New("tracebatch: parent reference cycle")
	ErrTimestampInversion  = errors.New("tracebatch: end timestamp precedes start timestamp")
	ErrReadFailed          = errors.New("tracebatch: underlying read failed")
	ErrInvalidArgument     = errors.New("tracebatch: invalid argument")
	ErrStop                = errors.New("tracebatch: callback requested stop")
)

// DecodeError describes a rejected stream location and cause.
type DecodeError struct {
	Code           ErrorCode
	Kind           error
	Offset         int64
	SpanIndex      int
	AttributeIndex int
	Field          string
	Detail         string
}

func (e *DecodeError) Error() string {
	var builder strings.Builder
	builder.WriteString("tracebatch: ")
	if e.Kind != nil {
		builder.WriteString(e.Kind.Error())
	} else {
		builder.WriteString(string(e.Code))
	}
	if e.SpanIndex >= 0 {
		fmt.Fprintf(&builder, " at span %d", e.SpanIndex)
	}
	if e.AttributeIndex >= 0 {
		fmt.Fprintf(&builder, " attribute %d", e.AttributeIndex)
	}
	if e.Field != "" {
		builder.WriteString(" field ")
		builder.WriteString(e.Field)
	}
	if e.Offset >= 0 {
		fmt.Fprintf(&builder, " offset %d", e.Offset)
	}
	if e.Detail != "" {
		builder.WriteString(": ")
		builder.WriteString(e.Detail)
	}
	return builder.String()
}

// Unwrap exposes the matching sentinel error.
func (e *DecodeError) Unwrap() error {
	return e.Kind
}

func decodeError(kind error, code ErrorCode, offset int64, spanIndex int, field, detail string) *DecodeError {
	return &DecodeError{
		Code:           code,
		Kind:           kind,
		Offset:         offset,
		SpanIndex:      spanIndex,
		AttributeIndex: -1,
		Field:          field,
		Detail:         detail,
	}
}

// Options controls parser safety limits and semantic validation.
type Options struct {
	MaxSpans                int
	MaxNameLength           int
	MaxAttributeKeyLength   int
	MaxAttributeValueLength int
	MaxAttributesPerSpan    int
	MaxSpanPayloadBytes     int
	ValidateSemantics       bool
}

// Option configures a decoder or encoder.
type Option func(*Options)

// DefaultOptions returns the secure production defaults.
func DefaultOptions() Options {
	return Options{
		MaxSpans:                DefaultMaxSpans,
		MaxNameLength:           DefaultMaxNameLength,
		MaxAttributeKeyLength:   DefaultMaxAttributeKeyLength,
		MaxAttributeValueLength: DefaultMaxAttributeValueLength,
		MaxAttributesPerSpan:    DefaultMaxAttributesPerSpan,
		MaxSpanPayloadBytes:     DefaultMaxSpanPayloadBytes,
		ValidateSemantics:       true,
	}
}

// WithMaxSpans limits the number of records in one batch.
func WithMaxSpans(max int) Option {
	return func(options *Options) { options.MaxSpans = max }
}

// WithMaxNameLength limits a span name in bytes.
func WithMaxNameLength(max int) Option {
	return func(options *Options) { options.MaxNameLength = max }
}

// WithMaxAttributeKeyLength limits an attribute key in bytes.
func WithMaxAttributeKeyLength(max int) Option {
	return func(options *Options) { options.MaxAttributeKeyLength = max }
}

// WithMaxAttributeValueLength limits string and bytes attribute values.
func WithMaxAttributeValueLength(max int) Option {
	return func(options *Options) { options.MaxAttributeValueLength = max }
}

// WithMaxAttributesPerSpan limits attribute count.
func WithMaxAttributesPerSpan(max int) Option {
	return func(options *Options) { options.MaxAttributesPerSpan = max }
}

// WithMaxSpanPayloadBytes limits the total declared variable payload of one span.
func WithMaxSpanPayloadBytes(max int) Option {
	return func(options *Options) { options.MaxSpanPayloadBytes = max }
}

// WithSemanticValidation enables or disables duplicate, cycle and timestamp checks.
func WithSemanticValidation(enabled bool) Option {
	return func(options *Options) { options.ValidateSemantics = enabled }
}

func normalizeOptions(options []Option) Options {
	normalized := DefaultOptions()
	for _, option := range options {
		if option != nil {
			option(&normalized)
		}
	}
	if normalized.MaxSpans <= 0 {
		normalized.MaxSpans = DefaultMaxSpans
	}
	if normalized.MaxNameLength <= 0 {
		normalized.MaxNameLength = DefaultMaxNameLength
	}
	if normalized.MaxAttributeKeyLength <= 0 {
		normalized.MaxAttributeKeyLength = DefaultMaxAttributeKeyLength
	}
	if normalized.MaxAttributeValueLength <= 0 {
		normalized.MaxAttributeValueLength = DefaultMaxAttributeValueLength
	}
	if normalized.MaxAttributesPerSpan <= 0 {
		normalized.MaxAttributesPerSpan = DefaultMaxAttributesPerSpan
	}
	if normalized.MaxSpanPayloadBytes <= 0 {
		normalized.MaxSpanPayloadBytes = DefaultMaxSpanPayloadBytes
	}
	return normalized
}
