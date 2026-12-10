package twamp

import "io"

// Encoder writes TWAMP-Control messages to an io.Writer using their exact
// fixed-size RFC wire layout.  It is safe for one goroutine; create one
// Encoder per control connection.
type Encoder struct {
	w   io.Writer
	buf []byte
}

// NewEncoder returns an Encoder writing to w.
func NewEncoder(w io.Writer) *Encoder {
	return &Encoder{w: w}
}

// Encode writes m to the underlying writer.  The message is appended into a
// reusable internal buffer so repeated encodes avoid allocations.
func (e *Encoder) Encode(m Message) error {
	if m == nil {
		return frameError(ErrLength, "message", "nil message")
	}
	e.buf = m.AppendEncode(e.buf[:0])
	n, err := e.w.Write(e.buf)
	if err != nil {
		return err
	}
	if n != len(e.buf) {
		return io.ErrShortWrite
	}
	return nil
}

// EncodeMessage is a convenience one-shot encoder: it appends m's wire
// encoding to w.
func EncodeMessage(w io.Writer, m Message) error {
	return NewEncoder(w).Encode(m)
}

// MarshalMessage returns the exact wire bytes of m.
func MarshalMessage(m Message) ([]byte, error) {
	if m == nil {
		return nil, frameError(ErrLength, "message", "nil message")
	}
	return m.MarshalBinary()
}
