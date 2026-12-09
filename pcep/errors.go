package pcep

import "errors"

// ErrorCode identifies a deterministic PCEP wire validation failure.
type ErrorCode string

const (
	CodeShortMessageHeader       ErrorCode = "short-message-header"
	CodeInvalidVersion           ErrorCode = "invalid-version"
	CodeMessageLengthTooSmall    ErrorCode = "message-length-too-small"
	CodeTruncatedMessage         ErrorCode = "truncated-message"
	CodeTrailingBytes            ErrorCode = "trailing-bytes"
	CodeShortObjectHeader        ErrorCode = "short-object-header"
	CodeObjectLengthTooSmall     ErrorCode = "object-length-too-small"
	CodeObjectLengthAlignment    ErrorCode = "object-length-not-aligned"
	CodeObjectExceedsMessage     ErrorCode = "object-exceeds-message"
	CodeReservedObjectCode       ErrorCode = "reserved-object-code"
	CodeUnsupportedObjectType    ErrorCode = "unsupported-object-type"
	CodeShortRP                  ErrorCode = "short-rp"
	CodeInvalidRequestID         ErrorCode = "invalid-request-id"
	CodeShortEndpoints           ErrorCode = "short-endpoints"
	CodeUnsupportedEndpointType  ErrorCode = "unsupported-endpoint-type"
	CodeShortLSPA                ErrorCode = "short-lspa"
	CodeInvalidPriority          ErrorCode = "invalid-priority"
	CodeInvalidTLV               ErrorCode = "invalid-tlv"
	CodeShortSubobjectHeader     ErrorCode = "short-subobject-header"
	CodeSubobjectLengthTooSmall  ErrorCode = "subobject-length-too-small"
	CodeSubobjectLengthAlignment ErrorCode = "subobject-length-not-aligned"
	CodeSubobjectExceedsObject   ErrorCode = "subobject-exceeds-object"
	CodeInvalidSubobject         ErrorCode = "invalid-subobject"
	CodeWrongMessageType         ErrorCode = "wrong-message-type"
	CodeMissingRP                ErrorCode = "missing-rp"
	CodeMissingEndpoints         ErrorCode = "missing-endpoints"
)

// ErrInvalid is the base sentinel for every malformed PCEP frame.
var ErrInvalid = errors.New("pcep: invalid PCEP message")

// Error describes a validation failure with its byte offset when known.
type Error struct {
	Code     ErrorCode
	Offset   int
	Field    string
	Expected int
	Actual   int
	Detail   string
}

func (e *Error) Error() string {
	msg := "pcep: " + string(e.Code)
	if e.Field != "" {
		msg += " field=" + e.Field
	}
	if e.Offset >= 0 {
		msg += " offset=" + itoa(e.Offset)
	}
	if e.Expected != 0 || e.Actual != 0 {
		msg += " expected=" + itoa(e.Expected) + " actual=" + itoa(e.Actual)
	}
	if e.Detail != "" {
		msg += ": " + e.Detail
	}
	return msg
}

// Unwrap allows errors.Is(err, ErrInvalid).
func (e *Error) Unwrap() error { return ErrInvalid }

func protocolError(code ErrorCode, offset int, field, detail string) *Error {
	return &Error{Code: code, Offset: offset, Field: field, Detail: detail}
}

func lengthError(code ErrorCode, offset int, field string, expected, actual int, detail string) *Error {
	return &Error{
		Code:     code,
		Offset:   offset,
		Field:    field,
		Expected: expected,
		Actual:   actual,
		Detail:   detail,
	}
}

// itoa avoids pulling strconv into the hottest error-formatting path.
func itoa(v int) string {
	if v == 0 {
		return "0"
	}
	negative := v < 0
	if negative {
		v = -v
	}
	var buf [20]byte
	i := len(buf)
	for v > 0 {
		i--
		buf[i] = byte('0' + v%10)
		v /= 10
	}
	if negative {
		i--
		buf[i] = '-'
	}
	return string(buf[i:])
}
