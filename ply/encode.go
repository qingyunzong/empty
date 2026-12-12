package ply

import (
	"bufio"
	"encoding/binary"
	"io"
)

type encodePhase uint8

const (
	encRecord encodePhase = iota
	encList
	encClosed
)

// Encoder serializes a binary PLY stream in the exact layout declared by
// its Header. Every write is checked against the current property position,
// so a stream cannot be emitted out of order or left unclosed. An Encoder
// is not safe for concurrent use, but separate Encoders share no state.
type Encoder struct {
	w      *bufio.Writer
	order  binary.ByteOrder
	header Header
	err    error

	phase          encodePhase
	elemIdx        int
	recordsWritten uint64
	propIdx        int
	listLeft       uint64
	recordOpen     bool
	scratch        [8]byte
}

// NewEncoder validates h, writes its canonical header to w, and returns an
// Encoder positioned at the first element record.
func NewEncoder(w io.Writer, h *Header) (*Encoder, error) {
	if h == nil {
		return nil, malformed("nil PLY header")
	}
	headerBytes, err := encodeHeader(h)
	if err != nil {
		return nil, err
	}
	order, _ := h.Format.byteOrder()
	e := &Encoder{
		w:      bufio.NewWriterSize(w, ioBufferSize),
		order:  order,
		header: *h,
		phase:  encRecord,
	}
	if _, err := e.w.Write(headerBytes); err != nil {
		return nil, err
	}
	return e, nil
}

// BeginElement opens one record of the element identified by index. Element
// indices must be used in header order, and each element must be opened
// exactly its declared number of times.
func (e *Encoder) BeginElement(index int) error {
	if e.err != nil {
		return e.err
	}
	if e.phase == encClosed {
		return e.sticky(ErrClosed)
	}
	if e.recordOpen {
		return e.sticky(malformed("previous element record was not ended"))
	}
	if index != e.elemIdx || index >= len(e.header.Elements) {
		return e.sticky(malformed("element index %d is not the next element", index))
	}
	elem := e.header.Elements[e.elemIdx]
	if e.recordsWritten >= elem.Count {
		return e.sticky(malformed("element %q already has its declared count of records", elem.Name))
	}
	e.propIdx = 0
	e.phase = encRecord
	e.recordOpen = true
	return nil
}

// WriteScalar writes one scalar property value. The value holds the raw
// bits of the value and must fit the property width.
func (e *Encoder) WriteScalar(value uint64) error {
	if e.err != nil {
		return e.err
	}
	if e.phase != encRecord {
		return e.sticky(malformed("scalar write is not allowed inside a list"))
	}
	if !e.recordOpen {
		return e.sticky(malformed("WriteScalar called without BeginElement"))
	}
	prop, err := e.recordProperty()
	if err != nil {
		return e.sticky(err)
	}
	if prop.IsList {
		return e.sticky(malformed("property %q is a list; call BeginList", prop.Name))
	}
	if err := e.writeScalar(prop.Type, value); err != nil {
		return e.sticky(err)
	}
	e.propIdx++
	return nil
}

// BeginList writes the list count and positions the encoder for exactly
// count WriteListValue calls.
func (e *Encoder) BeginList(count uint64) error {
	if e.err != nil {
		return e.err
	}
	if e.phase != encRecord {
		return e.sticky(malformed("nested lists are not allowed"))
	}
	if !e.recordOpen {
		return e.sticky(malformed("BeginList called without BeginElement"))
	}
	prop, err := e.recordProperty()
	if err != nil {
		return e.sticky(err)
	}
	if !prop.IsList {
		return e.sticky(malformed("property %q is scalar; call WriteScalar", prop.Name))
	}
	if err := e.writeScalar(prop.CountType, count); err != nil {
		return e.sticky(err)
	}
	e.listLeft = count
	e.phase = encList
	return nil
}

// WriteListValue writes one list item. The value holds the raw bits and
// must fit the item type width.
func (e *Encoder) WriteListValue(value uint64) error {
	if e.err != nil {
		return e.err
	}
	if e.phase != encList {
		return e.sticky(malformed("list value written outside a list"))
	}
	if e.listLeft == 0 {
		return e.sticky(malformed("more list values than the declared count"))
	}
	prop := e.header.Elements[e.elemIdx].Properties[e.propIdx]
	if err := e.writeScalar(prop.Type, value); err != nil {
		return e.sticky(err)
	}
	e.listLeft--
	return nil
}

// EndList finishes the current list property after every declared item was
// written.
func (e *Encoder) EndList() error {
	if e.err != nil {
		return e.err
	}
	if e.phase != encList {
		return e.sticky(malformed("EndList called without an open list"))
	}
	if e.listLeft != 0 {
		return e.sticky(malformed("list ended with %d items still expected", e.listLeft))
	}
	e.propIdx++
	e.phase = encRecord
	return nil
}

// EndElement closes one record and advances the element block when its full
// declared count has been written.
func (e *Encoder) EndElement() error {
	if e.err != nil {
		return e.err
	}
	if e.phase == encList {
		return e.sticky(malformed("element ended while a list was still open"))
	}
	if e.phase == encClosed {
		return e.sticky(ErrClosed)
	}
	if !e.recordOpen {
		return e.sticky(malformed("EndElement called without BeginElement"))
	}
	elem := e.header.Elements[e.elemIdx]
	if e.propIdx != len(elem.Properties) {
		return e.sticky(malformed("element %q record ended after %d of %d properties",
			elem.Name, e.propIdx, len(elem.Properties)))
	}
	e.recordOpen = false
	e.recordsWritten++
	if e.recordsWritten == elem.Count {
		e.elemIdx++
		e.recordsWritten = 0
		e.propIdx = 0
	}
	return nil
}

// WriteRecord writes one all-scalar record in a single call.
func (e *Encoder) WriteRecord(index int, values ...uint64) error {
	if err := e.BeginElement(index); err != nil {
		return err
	}
	elem := e.header.Elements[index]
	for propertyIndex, value := range values {
		if propertyIndex >= len(elem.Properties) || elem.Properties[propertyIndex].IsList {
			return e.sticky(malformed("WriteRecord only supports all-scalar elements"))
		}
		if err := e.WriteScalar(value); err != nil {
			return err
		}
	}
	if len(values) != len(elem.Properties) {
		return e.sticky(malformed("record for %q expects %d values, got %d",
			elem.Name, len(elem.Properties), len(values)))
	}
	return e.EndElement()
}

// Close verifies that every declared element block was written completely
// and flushes buffered bytes. It is safe to call repeatedly; later calls
// return ErrClosed.
func (e *Encoder) Close() error {
	if e.phase == encClosed {
		return ErrClosed
	}
	if e.err != nil {
		e.phase = encClosed
		return e.err
	}
	if e.elemIdx != len(e.header.Elements) {
		for e.elemIdx < len(e.header.Elements) &&
			e.header.Elements[e.elemIdx].Count == 0 && !e.recordOpen {
			e.elemIdx++
		}
	}
	if e.elemIdx != len(e.header.Elements) {
		elem := e.header.Elements[e.elemIdx]
		e.phase = encClosed
		return malformed("element %q closed with %d of %d records written",
			elem.Name, e.recordsWritten, elem.Count)
	}
	if err := e.w.Flush(); err != nil {
		e.phase = encClosed
		return err
	}
	e.phase = encClosed
	e.err = ErrClosed
	return nil
}

func (e *Encoder) recordProperty() (Property, error) {
	elem := e.header.Elements[e.elemIdx]
	if e.propIdx >= len(elem.Properties) {
		return Property{}, malformed("element %q record has no remaining property", elem.Name)
	}
	return elem.Properties[e.propIdx], nil
}

func (e *Encoder) sticky(err error) error {
	if e.err == nil {
		e.err = err
	}
	return e.err
}

func (e *Encoder) writeScalar(t ScalarType, value uint64) error {
	if !t.Valid() {
		return malformed("unknown scalar type")
	}
	width := t.Size()
	if width < 8 && value > (^uint64(0)>>(64-8*width)) {
		return overflowErr("value %d does not fit type %s", value, t)
	}

	switch width {
	case 1:
		e.scratch[0] = byte(value)
	case 2:
		e.order.PutUint16(e.scratch[:2], uint16(value))
	case 4:
		e.order.PutUint32(e.scratch[:4], uint32(value))
	default:
		e.order.PutUint64(e.scratch[:8], value)
	}
	_, err := e.w.Write(e.scratch[:width])
	return err
}
