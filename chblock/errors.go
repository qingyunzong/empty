package chblock

import (
	"errors"
	"fmt"
)

// Code identifies the class of a rejected stream or configuration.
type Code string

const (
	CodeOK                    Code = ""
	CodeInvalidConfig         Code = "invalid_config"
	CodeInvalidFormat         Code = "invalid_format"
	CodeVarUInt               Code = "invalid_varuint"
	CodeVarUIntTooLong        Code = "varuint_too_long"
	CodeVarUIntOverflow       Code = "varuint_overflow"
	CodeTruncated             Code = "truncated_stream"
	CodeReader                Code = "reader_error"
	CodeBudget                Code = "memory_budget_exceeded"
	CodeTooManyRows           Code = "too_many_rows"
	CodeTooManyColumns        Code = "too_many_columns"
	CodeTooManyFields         Code = "too_many_block_info_fields"
	CodeStringTooLarge        Code = "string_too_large"
	CodeNameTooLarge          Code = "column_name_too_large"
	CodeTypeTooLarge          Code = "column_type_too_large"
	CodeInvalidType           Code = "invalid_type"
	CodeUnsupportedType       Code = "unsupported_type"
	CodeNestingTooDeep        Code = "nesting_too_deep"
	CodeArrayOffset           Code = "array_offsets_not_monotonic"
	CodeArrayCount            Code = "array_count_too_large"
	CodeLowCardinalityVersion Code = "low_cardinality_version"
	CodeLowCardinalityFlags   Code = "low_cardinality_flags"
	CodeLowCardinalityWidth   Code = "low_cardinality_index_width"
	CodeLowCardinalityIndex   Code = "low_cardinality_index_out_of_range"
	CodeLowCardinalityRows    Code = "low_cardinality_row_count"
	CodeBlockInfo             Code = "invalid_block_info"
	CodeEncode                Code = "encode_error"
)

// Sentinel errors allow callers to classify failures with errors.Is.
var (
	ErrInvalidConfig         = errors.New("chblock: invalid configuration")
	ErrInvalidFormat         = errors.New("chblock: invalid format")
	ErrVarUInt               = errors.New("chblock: invalid VarUInt encoding")
	ErrVarUIntTooLong        = fmt.Errorf("%w: more than 10 bytes", ErrVarUInt)
	ErrVarUIntOverflow       = fmt.Errorf("%w: shift exceeds uint64", ErrVarUInt)
	ErrTruncated             = errors.New("chblock: truncated binary stream")
	ErrBudgetExceeded        = errors.New("chblock: per-block memory budget exceeded")
	ErrTooManyRows           = errors.New("chblock: declared row count exceeds limit")
	ErrTooManyColumns        = errors.New("chblock: declared column count exceeds limit")
	ErrTooManyFields         = errors.New("chblock: too many BlockInfo fields")
	ErrStringTooLarge        = errors.New("chblock: string length exceeds limit")
	ErrNameTooLarge          = errors.New("chblock: column name length exceeds limit")
	ErrTypeTooLarge          = errors.New("chblock: column type length exceeds limit")
	ErrInvalidType           = errors.New("chblock: invalid ClickHouse type expression")
	ErrUnsupportedType       = errors.New("chblock: unsupported ClickHouse type")
	ErrNestingTooDeep        = errors.New("chblock: type nesting depth exceeds limit")
	ErrArrayOffset           = errors.New("chblock: array offsets are not non-decreasing")
	ErrArrayCount            = errors.New("chblock: array element count exceeds limit")
	ErrLowCardinalityVersion = errors.New("chblock: unsupported LowCardinality version")
	ErrLowCardinalityFlags   = errors.New("chblock: unsupported LowCardinality flags")
	ErrLowCardinalityWidth   = errors.New("chblock: LowCardinality index width does not fit dictionary")
	ErrLowCardinalityIndex   = errors.New("chblock: LowCardinality index references missing dictionary key")
	ErrLowCardinalityRows    = errors.New("chblock: LowCardinality index row count does not match block")
	ErrBlockInfo             = errors.New("chblock: invalid Native BlockInfo")
	ErrEncode                = errors.New("chblock: cannot encode block")
)

// ProtocolError describes a rejected wire stream or an invalid in-memory block.
type ProtocolError struct {
	Code    Code
	Format  Format
	Stage   string
	Offset  int64
	Column  string
	Message string
	Err     error
}

// Error is retained as a concise alias for callers that prefer that name.
type Error = ProtocolError

func (e *ProtocolError) Error() string {
	var b []byte
	if e.Code != CodeOK {
		b = append(b, string(e.Code)...)
	}
	if e.Format != "" {
		b = append(b, " ["...)
		b = append(b, string(e.Format)...)
		b = append(b, ']')
	}
	if e.Stage != "" {
		b = append(b, ' ')
		b = append(b, e.Stage...)
	}
	if e.Column != "" {
		b = append(b, " column="...)
		b = append(b, e.Column...)
	}
	if e.Offset > 0 {
		b = append(b, fmt.Sprintf(" offset=%d", e.Offset)...)
	}
	if e.Message != "" {
		if len(b) != 0 {
			b = append(b, ": "...)
		}
		b = append(b, e.Message...)
	}
	if e.Err != nil && e.Message == "" {
		b = append(b, ": "...)
		b = append(b, e.Err.Error()...)
	}
	return string(b)
}

func (e *ProtocolError) Unwrap() error { return e.Err }

// AsProtocolError returns the first *ProtocolError in err's chain.
func AsProtocolError(err error) (*ProtocolError, bool) {
	var pe *ProtocolError
	if errors.As(err, &pe) {
		return pe, true
	}
	return nil, false
}

// IsCode reports whether err is a ProtocolError with the given code.
func IsCode(err error, code Code) bool {
	pe, ok := AsProtocolError(err)
	return ok && pe.Code == code
}
