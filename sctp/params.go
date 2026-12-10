package sctp

import "encoding/binary"

const parameterHeaderLength = 4

// Parameter is one Type-Length-Value parameter (RFC 4960 section 3.2.1) or,
// for ERROR chunks, one error cause with the identical 4-byte-header layout.
type Parameter struct {
	Type   uint16
	Length uint16
	Value  []byte
}

// ParameterVisitor receives TLV parameters while walking a parameter area.
type ParameterVisitor func(index int, parameter Parameter) error

// IterateParameters walks the TLV parameter area of an INIT, INIT ACK,
// HEARTBEAT or ERROR chunk. The same layout applies to ERROR causes, so the
// method works on chunk values with the fixed chunk header already stripped.
// Every parameter length and four-byte padding is bounds-checked before the
// visitor runs.
func IterateParameters(area []byte, visit ParameterVisitor) (err error) {
	defer recoverError(&err)
	if visit == nil {
		return errNilVisitor
	}
	offset := 0
	for index := 0; offset < len(area); index++ {
		if len(area)-offset < parameterHeaderLength {
			return ErrParameterTooShort
		}
		paramType := binary.BigEndian.Uint16(area[offset:])
		length := int(binary.BigEndian.Uint16(area[offset+2:]))
		if length < parameterHeaderLength {
			return ErrParameterLengthTooSmall
		}
		remaining := len(area) - offset
		if length > remaining {
			return ErrParameterOverflow
		}
		valueStart := offset + parameterHeaderLength
		parameter := Parameter{
			Type:   paramType,
			Length: uint16(length),
			Value:  area[valueStart : offset+length],
		}
		if err := visit(index, parameter); err != nil {
			return err
		}
		padded := (length + chunkAlignment - 1) &^ (chunkAlignment - 1)
		if padded > remaining {
			return ErrParameterPaddingOverflow
		}
		offset += padded
	}
	return nil
}

// Parameters walks the TLV area of a chunk using a caller-supplied offset
// (INIT/INIT ACK use 20, HEARTBEAT/ERROR use 0).
func (c Chunk) Parameters(fixedHeaderSize int, visit ParameterVisitor) (err error) {
	defer recoverError(&err)
	if fixedHeaderSize < 0 || fixedHeaderSize > len(c.Value) {
		return ErrParameterOverflow
	}
	return IterateParameters(c.Value[fixedHeaderSize:], visit)
}
