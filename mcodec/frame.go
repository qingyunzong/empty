package mcodec

import "strconv"

// BinaryFrame is a fully decoded Memcached binary frame. Slices reference the
// decoder's internal buffer and are invalidated by the next Feed/Next call.
type BinaryFrame struct {
	Kind         FrameKind
	Magic        uint8
	Opcode       uint8
	KeyLength    uint16
	ExtrasLength uint8
	DataType     uint8
	// Status is meaningful only for responses; zero for requests.
	Status uint16
	// VBucketID is meaningful only for requests; zero for responses.
	VBucketID uint16
	Opaque    uint32
	CAS       uint64
	Extras    []byte
	Key       []byte
	Value     []byte
	// Raw is the complete on-wire frame including the 24-byte header.
	Raw []byte
}

// FlagArity describes how many bytes a Meta flag token carries after its
// letter.
type FlagArity uint8

const (
	// ArityNone flags never carry a value (bare letter).
	ArityNone FlagArity = iota
	// ArityValue flags require a value after the letter.
	ArityValue
	// ArityFlex flags may appear bare or with a value.
	ArityFlex
)

// MetaToken is one flag token of a Meta command, e.g. "q" or "O37".
type MetaToken struct {
	// Flag is the single letter identifying the flag.
	Flag byte
	// Arity is the table-defined arity of the flag.
	Arity FlagArity
	// Value is the raw value bytes, nil for bare boolean flags.
	Value []byte
	// Raw is the complete token as seen on the wire.
	Raw []byte
}

// HasValue reports whether the token carried a value.
func (t MetaToken) HasValue() bool { return t.Value != nil }

// Uint parses the token value as an unsigned base-10 integer.
func (t MetaToken) Uint() (uint64, error) {
	if t.Value == nil {
		return 0, strconv.ErrSyntax
	}
	return parseUintBytes(t.Value)
}

// Int parses the token value as a signed base-10 integer.
func (t MetaToken) Int() (int64, error) {
	if t.Value == nil {
		return 0, strconv.ErrSyntax
	}
	return parseIntBytes(t.Value)
}

// MetaFrame is a fully decoded Meta Text frame.
type MetaFrame struct {
	Kind FrameKind
	// Command is the verb token, e.g. "mg", "ms", "HD", "VA", "EN".
	Command []byte
	// Key is the positional key for request commands; nil for responses.
	Key []byte
	// Args holds the remaining positional arguments (datlen / casid).
	Args [][]byte
	// Flags holds every flag token in wire order.
	Flags []MetaToken
	// Value is the value block for "ms"/"VA" frames; nil otherwise.
	Value []byte
	// Message is the free-form error text of an "EN" response; nil otherwise.
	Message []byte
	// Raw is the complete on-wire frame including CRLF and value block.
	Raw []byte
}

// Flag returns the token carrying flag letter c and whether it was present.
func (f *MetaFrame) Flag(c byte) (MetaToken, bool) {
	for i := range f.Flags {
		if f.Flags[i].Flag == c {
			return f.Flags[i], true
		}
	}
	return MetaToken{}, false
}

// Datlen parses the first positional argument of an "ms" request or "VA"
// response as the value length.
func (f *MetaFrame) Datlen() (uint64, error) {
	if len(f.Args) == 0 {
		return 0, strconv.ErrSyntax
	}
	return parseUintBytes(f.Args[0])
}

// Frame is the union returned by Decoder.Next. Exactly one of Binary or Meta
// is non-nil according to Protocol.
type Frame struct {
	Protocol Protocol
	Binary   *BinaryFrame
	Meta     *MetaFrame
}

// Reset drops decoded references so the frame storage can be reused.
func (f *Frame) Reset() {
	f.Protocol = ProtocolUnknown
	if f.Binary != nil {
		b := f.Binary
		*b = BinaryFrame{}
	}
	if f.Meta != nil {
		m := f.Meta
		*m = MetaFrame{Flags: m.Flags[:0]}
	}
}

// Clone returns a frame whose payloads are owned copies, independent of the
// decoder buffer.
func (f *Frame) Clone() *Frame {
	out := &Frame{Protocol: f.Protocol}
	if f.Binary != nil {
		src := f.Binary
		dst := &BinaryFrame{
			Kind: src.Kind, Magic: src.Magic, Opcode: src.Opcode,
			KeyLength: src.KeyLength, ExtrasLength: src.ExtrasLength,
			DataType: src.DataType, Status: src.Status, VBucketID: src.VBucketID,
			Opaque: src.Opaque, CAS: src.CAS,
			Extras: cloneBytes(src.Extras),
			Key:    cloneBytes(src.Key),
			Value:  cloneBytes(src.Value),
			Raw:    cloneBytes(src.Raw),
		}
		out.Binary = dst
	}
	if f.Meta != nil {
		src := f.Meta
		dst := &MetaFrame{
			Kind:    src.Kind,
			Command: cloneBytes(src.Command),
			Key:     cloneBytes(src.Key),
			Value:   cloneBytes(src.Value),
			Message: cloneBytes(src.Message),
			Raw:     cloneBytes(src.Raw),
			Flags:   make([]MetaToken, len(src.Flags)),
			Args:    make([][]byte, len(src.Args)),
		}
		for i, t := range src.Flags {
			dst.Flags[i] = MetaToken{
				Flag:  t.Flag,
				Arity: t.Arity,
				Value: cloneBytes(t.Value),
				Raw:   cloneBytes(t.Raw),
			}
		}
		for i, a := range src.Args {
			dst.Args[i] = cloneBytes(a)
		}
		out.Meta = dst
	}
	return out
}

func cloneBytes(b []byte) []byte {
	if b == nil {
		return nil
	}
	c := make([]byte, len(b))
	copy(c, b)
	return c
}

func parseUintBytes(b []byte) (uint64, error) {
	if len(b) == 0 {
		return 0, strconv.ErrSyntax
	}
	var n uint64
	for _, c := range b {
		if c < '0' || c > '9' {
			return 0, strconv.ErrSyntax
		}
		n = n*10 + uint64(c-'0')
		if n > (1<<63)-1 {
			return 0, strconv.ErrRange
		}
	}
	return n, nil
}

func parseIntBytes(b []byte) (int64, error) {
	if len(b) == 0 {
		return 0, strconv.ErrSyntax
	}
	neg := false
	if b[0] == '-' {
		neg = true
		b = b[1:]
	}
	n, err := parseUintBytes(b)
	if err != nil {
		return 0, err
	}
	if neg {
		if n > 1<<63 {
			return 0, strconv.ErrRange
		}
		return -int64(n), nil
	}
	if n > 1<<63-1 {
		return 0, strconv.ErrRange
	}
	return int64(n), nil
}
