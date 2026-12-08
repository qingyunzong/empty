package pgwire

import (
	"errors"
	"math"
)

// Reader is a bounds-checked cursor over a single frame payload. Every read
// that would leave the payload records ErrOutOfBounds; subsequent reads on a
// failed Reader return zero values without panicking.
type Reader struct {
	buf []byte
	pos int
	err error
}

// NewReader wraps a frame payload.
func NewReader(payload []byte) *Reader {
	return &Reader{buf: payload}
}

// Err returns the first cursor error, if any.
func (r *Reader) Err() error { return r.err }

// Pos returns the current cursor offset.
func (r *Reader) Pos() int { return r.pos }

// Len returns the remaining byte count.
func (r *Reader) Len() int {
	if r.pos > len(r.buf) {
		return 0
	}
	return len(r.buf) - r.pos
}

func (r *Reader) fail(err error) {
	if r.err == nil {
		r.err = err
	}
}

// Byte reads one byte.
func (r *Reader) Byte() byte {
	if r.err != nil || r.pos >= len(r.buf) {
		r.fail(ErrOutOfBounds)
		return 0
	}
	v := r.buf[r.pos]
	r.pos++
	return v
}

// Int16 reads a big-endian int16.
func (r *Reader) Int16() int16 {
	if r.err != nil || r.pos+2 > len(r.buf) {
		r.fail(ErrOutOfBounds)
		return 0
	}
	v := int16(uint16(r.buf[r.pos])<<8 | uint16(r.buf[r.pos+1]))
	r.pos += 2
	return v
}

// Uint16 reads a big-endian uint16.
func (r *Reader) Uint16() uint16 { return uint16(r.Int16()) }

// Int32 reads a big-endian int32.
func (r *Reader) Int32() int32 {
	if r.err != nil || r.pos+4 > len(r.buf) {
		r.fail(ErrOutOfBounds)
		return 0
	}
	v := int32(uint32(r.buf[r.pos])<<24 | uint32(r.buf[r.pos+1])<<16 |
		uint32(r.buf[r.pos+2])<<8 | uint32(r.buf[r.pos+3]))
	r.pos += 4
	return v
}

// Uint32 reads a big-endian uint32.
func (r *Reader) Uint32() uint32 { return uint32(r.Int32()) }

// Bytes reads exactly n bytes (zero-copy).
func (r *Reader) Bytes(n int) []byte {
	if n < 0 || r.err != nil || r.pos+n > len(r.buf) {
		r.fail(ErrOutOfBounds)
		return nil
	}
	v := r.buf[r.pos : r.pos+n : r.pos+n]
	r.pos += n
	return v
}

// CString reads a NUL-terminated string. The returned bytes exclude the
// terminator. A missing 0x00 byte yields ErrUnterminatedString.
func (r *Reader) CString() []byte {
	if r.err != nil {
		return nil
	}
	for i := r.pos; i < len(r.buf); i++ {
		if r.buf[i] == 0 {
			v := r.buf[r.pos:i:i]
			r.pos = i + 1
			return v
		}
	}
	r.fail(ErrUnterminatedString)
	return nil
}

// CStringText is the string-typed form of CString.
func (r *Reader) CStringText() string {
	b := r.CString()
	return string(b)
}

// ExactEnd reports whether every payload byte was consumed.
func (r *Reader) ExactEnd() error {
	if r.err != nil {
		return r.err
	}
	if r.pos != len(r.buf) {
		return join(ErrTrailingBytes, "pgwire: %d trailing byte(s)", len(r.buf)-r.pos)
	}
	return nil
}

// BindParam is one Bind parameter value. Value is nil for SQL NULL.
type BindParam struct {
	// Format is 0 for text, 1 for binary.
	Format uint16
	// Value holds the raw parameter bytes; nil means NULL.
	Value []byte
}

// BindMessage is the decoded content of a Bind ('B') frame.
type BindMessage struct {
	Portal       string
	Statement    string
	Params       []BindParam
	ResultFormat []uint16
}

// ParseMessage is the decoded content of a Parse ('P') frame.
type ParseMessage struct {
	Name      string
	Query     string
	ParamOIDs []uint32
}

// ExecuteMessage is the decoded content of an Execute ('E') frame.
type ExecuteMessage struct {
	Portal  string
	MaxRows uint32
}

// QueryMessage is the decoded content of a simple Query ('Q') frame.
type QueryMessage struct {
	Query string
}

// ParseBind fully validates a Bind payload, including format-code/parameter
// count boundaries and NUL terminators.
func ParseBind(payload []byte) (*BindMessage, error) {
	r := NewReader(payload)
	msg := &BindMessage{
		Portal:    r.CStringText(),
		Statement: r.CStringText(),
	}

	paramCount := int(r.Uint16())
	if r.Err() == nil && paramCount > r.Len()/2 {
		// A count that cannot possibly fit in the remaining bytes is wrong.
		r.fail(join(ErrOutOfBounds, "pgwire: parameter count %d exceeds remaining payload", paramCount))
	}

	paramFormats := make([]uint16, 0, boundedCap(paramCount))
	for i := 0; i < paramCount; i++ {
		paramFormats = append(paramFormats, r.Uint16())
	}

	// The value count is the real parameter count. The format-code count is
	// valid at 0 (all text), 1 (one shared code) or exactly the parameter
	// count; anything else is a wire-level count mismatch.
	valueCount := int(r.Uint16())
	if r.Err() == nil && len(paramFormats) > 1 && len(paramFormats) != valueCount {
		r.fail(join(ErrCountMismatch, "pgwire: %d parameter value(s) but %d format code(s)", valueCount, len(paramFormats)))
	}

	msg.Params = make([]BindParam, 0, boundedCap(valueCount))
	for i := 0; i < valueCount; i++ {
		length := r.Int32()
		if r.Err() != nil {
			break
		}
		param := BindParam{}
		switch len(paramFormats) {
		case 0:
			param.Format = 0 // all text
		case 1:
			param.Format = paramFormats[0]
		default:
			param.Format = paramFormats[i]
		}
		if length == -1 {
			param.Value = nil
		} else {
			if length < 0 || int(length) > r.Len() {
				r.fail(join(ErrOutOfBounds, "pgwire: parameter %d length %d out of bounds", i, length))
				break
			}
			param.Value = r.Bytes(int(length))
		}
		msg.Params = append(msg.Params, param)
	}

	resultCount := int(r.Uint16())
	msg.ResultFormat = make([]uint16, 0, boundedCap(resultCount))
	for i := 0; i < resultCount; i++ {
		msg.ResultFormat = append(msg.ResultFormat, r.Uint16())
	}

	if err := r.Err(); err != nil {
		return nil, err
	}
	if err := r.ExactEnd(); err != nil {
		return nil, err
	}
	return msg, nil
}

// ParseParse fully validates a Parse payload.
func ParseParse(payload []byte) (*ParseMessage, error) {
	r := NewReader(payload)
	msg := &ParseMessage{
		Name:  r.CStringText(),
		Query: r.CStringText(),
	}
	count := int(r.Uint16())
	if r.Err() == nil && count > r.Len()/4 {
		r.fail(join(ErrOutOfBounds, "pgwire: OID count %d exceeds remaining payload", count))
	}
	msg.ParamOIDs = make([]uint32, 0, boundedCap(count))
	for i := 0; i < count; i++ {
		msg.ParamOIDs = append(msg.ParamOIDs, r.Uint32())
	}
	if err := r.Err(); err != nil {
		return nil, err
	}
	return msg, r.ExactEnd()
}

// ParseExecute fully validates an Execute payload.
func ParseExecute(payload []byte) (*ExecuteMessage, error) {
	r := NewReader(payload)
	msg := &ExecuteMessage{
		Portal:  r.CStringText(),
		MaxRows: r.Uint32(),
	}
	if err := r.Err(); err != nil {
		return nil, err
	}
	return msg, r.ExactEnd()
}

// ParseQuery validates a simple Query payload (single NUL-terminated string).
func ParseQuery(payload []byte) (*QueryMessage, error) {
	r := NewReader(payload)
	q := r.CStringText()
	if err := r.Err(); err != nil {
		return nil, err
	}
	if err := r.ExactEnd(); err != nil {
		return nil, err
	}
	return &QueryMessage{Query: q}, nil
}

// ParseStartup splits a startup frame payload into the protocol version and
// the key/value parameter pairs. The final empty terminating string is
// required; its absence yields ErrUnterminatedString.
func ParseStartup(payload []byte) (version uint32, params map[string]string, err error) {
	r := NewReader(payload)
	version = r.Uint32()
	if r.Err() != nil {
		return 0, nil, r.Err()
	}
	params = make(map[string]string)
	for r.Len() > 0 {
		key := r.CStringText()
		if r.Err() != nil {
			return 0, nil, r.Err()
		}
		if len(key) == 0 {
			break // terminal empty string
		}
		value := r.CStringText()
		if r.Err() != nil {
			return 0, nil, r.Err()
		}
		params[key] = value
	}
	if err := r.ExactEnd(); err != nil {
		return 0, nil, err
	}
	return version, params, nil
}

// boundedCap keeps allocations sane when a stream declares a huge count.
func boundedCap(n int) int {
	if n < 0 || n > math.MaxInt32 {
		return 0
	}
	return n
}

// IsFatal reports whether the framer can never recover without Reset.
func IsFatal(err error) bool {
	return errors.Is(err, ErrBadLength) || errors.Is(err, ErrHardError)
}
