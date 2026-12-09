package zcl

import "errors"

// DecodeFunc decodes one complete unit from the head of buf and returns the
// unit together with the number of bytes consumed. It must return
// ErrTruncated (wrapped or bare) when buf does not yet hold a full unit, and
// must never partially consume buf in that case because Reader-based decoders
// only advance after every bound check succeeds.
type DecodeFunc[T any] func(buf []byte) (unit T, consumed int, err error)

// Assembler turns an arbitrary stream of byte chunks into complete decoded
// units. It accumulates bytes until DecodeFunc can consume a full unit, then
// retains the unconsumed tail for the next unit.
//
// Because the underlying decoders are pure slice functions, feeding N one-byte
// chunks yields an identical unit sequence to feeding the same N bytes in a
// single chunk or any other partition.
type Assembler[T any] struct {
	decode DecodeFunc[T]
	buf    []byte
}

// NewAssembler binds decode to a fresh incremental assembler.
func NewAssembler[T any](decode DecodeFunc[T]) *Assembler[T] {
	return &Assembler[T]{decode: decode}
}

// Feed appends chunk and extracts every unit that can currently be decoded.
// A partial trailing unit is buffered internally; call Feed again with more
// bytes to continue. An invalid (non-truncation) error stops extraction and is
// returned together with any units already produced from chunk.
func (a *Assembler[T]) Feed(chunk []byte) ([]T, error) {
	if len(chunk) > 0 {
		a.buf = append(a.buf, chunk...)
	}
	var units []T
	for len(a.buf) > 0 {
		unit, consumed, err := a.decode(a.buf)
		if IsTruncated(err) {
			return units, nil
		}
		if err != nil {
			return units, err
		}
		if consumed <= 0 || consumed > len(a.buf) {
			// Defensive: a well-formed DecodeFunc never reports this; treat it
			// as an internal contract violation rather than looping forever.
			return units, ErrLength
		}
		units = append(units, unit)
		a.buf = a.buf[consumed:]
	}
	// Normalize to nil when empty so repeated empty feeds do not grow state.
	if len(a.buf) == 0 {
		a.buf = nil
	}
	return units, nil
}

// Buffered reports how many undecoded bytes are currently held.
func (a *Assembler[T]) Buffered() int { return len(a.buf) }

// Reset discards all buffered bytes.
func (a *Assembler[T]) Reset() { a.buf = nil }

// IsTruncated reports whether err (or any error it wraps) is ErrTruncated.
func IsTruncated(err error) bool {
	return errors.Is(err, ErrTruncated)
}
