package ply

import (
	"encoding/binary"
	"io"
)

type decodePhase uint8

const (
	phaseHeader decodePhase = iota
	phaseElement
	phaseRecord
	phaseList
	phaseDone
)

// Decoder streams binary PLY events from an io.Reader using bounded,
// decoder-private buffers. A Decoder is not safe for concurrent use, but
// separate Decoders share no mutable state and may run concurrently.
type Decoder struct {
	r      *streamReader
	order  binary.ByteOrder
	header Header
	err    error

	phase     decodePhase
	elemIdx   int
	propIdx   int
	elemLeft  uint64
	listLeft  uint64
	listType  ScalarType
	listCount ScalarType

	event   Event
	tail    [1]byte
	scratch [8]byte
}

// NewDecoder reads and validates the PLY header. The returned Decoder is
// positioned at the first body byte and never touches the stream again
// beyond the declared layout.
func NewDecoder(r io.Reader) (*Decoder, error) {
	h, sr, err := readHeader(r)
	if err != nil {
		return nil, err
	}
	order, _ := h.Format.byteOrder()
	d := &Decoder{
		r:        sr,
		order:    order,
		header:   *h,
		phase:    phaseHeader,
		elemIdx:  0,
		propIdx:  -1,
		listLeft: 0,
	}
	d.event.PropertyIndex = -1
	return d, nil
}

// Header returns the validated PLY layout.
func (d *Decoder) Header() *Header {
	h := d.header
	return &h
}

// Next returns the next delimited event. It returns io.EOF once the whole
// declared layout has been consumed exactly. Truncated or malformed input
// yields a wrapped sentinel error; subsequent calls repeat the stored error.
// The returned pointer is reused and only valid until the next call.
func (d *Decoder) Next() (*Event, error) {
	if d.err != nil {
		return nil, d.err
	}

	for {
		switch d.phase {
		case phaseHeader:
			if d.elemIdx >= len(d.header.Elements) {
				return d.finish()
			}
			d.elemLeft = d.header.Elements[d.elemIdx].Count
			d.emitBoundary(EventElementStart, TypeInvalid)
			d.phase = phaseElement
			return &d.event, nil

		case phaseElement:
			if d.elemLeft == 0 {
				d.emitBoundary(EventElementEnd, TypeInvalid)
				d.elemIdx++
				d.phase = phaseHeader
				return &d.event, nil
			}
			d.elemLeft--
			d.propIdx = 0
			if len(d.header.Elements[d.elemIdx].Properties) == 0 {
				continue
			}
			d.phase = phaseRecord

		case phaseRecord:
			elem := d.header.Elements[d.elemIdx]
			if d.propIdx >= len(elem.Properties) {
				d.phase = phaseElement
				continue
			}
			prop := elem.Properties[d.propIdx]
			if !prop.IsList {
				value, err := d.readScalar(prop.Type)
				if err != nil {
					return nil, d.fail(err)
				}
				d.emitValue(EventScalar, prop.Type, value)
				d.propIdx++
				return &d.event, nil
			}

			countValue, err := d.readScalar(prop.CountType)
			if err != nil {
				return nil, d.fail(err)
			}
			if prop.CountType.Signed() && signExtended(prop.CountType, countValue) < 0 {
				return nil, d.fail(malformed("negative list length for property %q", prop.Name))
			}
			if _, overflow := mulOverflow(countValue, uint64(prop.Type.Size())); overflow {
				return nil, d.fail(overflowErr("list payload size for property %q", prop.Name))
			}
			d.listLeft = countValue
			d.listCount = prop.CountType
			d.listType = prop.Type
			d.emitValue(EventListStart, prop.CountType, countValue)
			d.phase = phaseList
			return &d.event, nil

		case phaseList:
			if d.listLeft == 0 {
				d.emitBoundary(EventListEnd, TypeInvalid)
				d.propIdx++
				d.phase = phaseRecord
				return &d.event, nil
			}
			value, err := d.readScalar(d.listType)
			if err != nil {
				return nil, d.fail(err)
			}
			d.emitValue(EventListValue, d.listType, value)
			d.listLeft--
			return &d.event, nil

		case phaseDone:
			return nil, d.err

		default:
			return nil, d.fail(malformed("decoder reached an unknown state"))
		}
	}
}

func (d *Decoder) finish() (*Event, error) {
	n, err := d.r.Read(d.tail[:])
	if n != 0 {
		return nil, d.fail(malformed("trailing bytes remain after the declared layout"))
	}
	if err == nil {
		return nil, d.fail(malformed("reader returned no byte and no error"))
	}
	if err != io.EOF {
		return nil, d.fail(err)
	}
	d.err = io.EOF
	d.phase = phaseDone
	return nil, io.EOF
}

func (d *Decoder) emitBoundary(kind EventKind, t ScalarType) {
	d.event.Kind = kind
	d.event.ElementIndex = d.elemIdx
	d.event.PropertyIndex = -1
	d.event.Type = t
	d.event.Value = 0
}

func (d *Decoder) emitValue(kind EventKind, t ScalarType, value uint64) {
	d.event.Kind = kind
	d.event.ElementIndex = d.elemIdx
	d.event.PropertyIndex = d.propIdx
	d.event.Type = t
	d.event.Value = value
}

func (d *Decoder) fail(err error) error {
	if d.err == nil {
		d.err = err
	}
	d.phase = phaseDone
	return d.err
}

func signExtended(t ScalarType, raw uint64) int64 {
	switch t.Size() {
	case 1:
		return int64(int8(raw))
	case 2:
		return int64(int16(raw))
	case 4:
		return int64(int32(raw))
	default:
		return int64(raw)
	}
}

func (d *Decoder) readScalar(t ScalarType) (uint64, error) {
	width := t.Size()
	if width <= 0 {
		return 0, malformed("unknown scalar type")
	}
	if err := d.r.readFull(d.scratch[:width]); err != nil {
		return 0, err
	}

	switch width {
	case 1:
		return uint64(d.scratch[0]), nil
	case 2:
		return uint64(d.order.Uint16(d.scratch[:2])), nil
	case 4:
		return uint64(d.order.Uint32(d.scratch[:4])), nil
	default:
		return d.order.Uint64(d.scratch[:8]), nil
	}
}
