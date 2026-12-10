package smbd

import "io"

// Marshal validates f and returns its wire encoding. For a DataTransfer
// the DataLength field is derived from len(Data); DataOffset defaults to
// HeaderSize when a payload is present and no explicit offset is set.
func Marshal(f Frame) ([]byte, error) {
	if f == nil {
		return nil, ErrInvalidVersion
	}
	if err := f.validate(); err != nil {
		return nil, err
	}
	return f.appendTo(nil), nil
}

// AppendMarshal validates f and appends its wire encoding to dst,
// returning the extended slice.
func AppendMarshal(dst []byte, f Frame) ([]byte, error) {
	if err := f.validate(); err != nil {
		return nil, err
	}
	return f.appendTo(dst), nil
}

// Encoder writes SMBD frames to an io.Writer, validating each frame
// before it goes on the wire.
type Encoder struct {
	w   io.Writer
	buf []byte
}

// NewEncoder returns an Encoder writing to w.
func NewEncoder(w io.Writer) *Encoder {
	return &Encoder{w: w}
}

// Encode validates f and writes its wire encoding to the underlying
// writer.
func (e *Encoder) Encode(f Frame) error {
	if err := f.validate(); err != nil {
		return err
	}
	e.buf = f.appendTo(e.buf[:0])
	_, err := e.w.Write(e.buf)
	return err
}
