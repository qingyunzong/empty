package drda

import "encoding/binary"

// ParseDDMObjects validates every DDM object in a DSS payload. The base offset
// is the position of payload[0] in the enclosing Frame.Raw.
func ParseDDMObjects(payload []byte, baseOffset int, cfg Config) ([]Object, error) {
	cfg = cfg.normalized()
	objects := make([]Object, 0, 1)
	pos := 0

	for pos < len(payload) {
		start := pos
		if len(payload)-pos < 2 {
			return objects, protocolError(CodeObjectLengthMismatch, baseOffset+pos,
				"trailing byte remains before the next DDM LL")
		}

		shortLength := int(binary.BigEndian.Uint16(payload[pos : pos+2]))

		if cfg.AllowExtendedLength && uint16(shortLength) == ExtendedLengthMarker {
			if len(payload)-pos < ExtendedDDMHeaderSize {
				return objects, protocolError(CodeWrongExtendedLength, baseOffset+pos,
					"extended DDM length prefix or CP is truncated")
			}
			extendedLength := binary.BigEndian.Uint32(payload[pos+2 : pos+6])
			if extendedLength < uint32(ExtendedDDMHeaderSize) {
				return objects, protocolError(CodeWrongExtendedLength, baseOffset+pos,
					"extended DDM length is smaller than its prefix and CP")
			}
			span := int(extendedLength)
			if uint64(extendedLength) > uint64(len(payload)-pos) {
				return objects, protocolError(CodeObjectLengthMismatch, baseOffset+pos,
					"extended DDM length crosses the enclosing DSS boundary")
			}
			if span > cfg.MaxObjectLength {
				return objects, protocolError(CodeObjectLengthGreaterMaximum, baseOffset+pos,
					"extended DDM object exceeds configured maximum")
			}
			codePoint := binary.BigEndian.Uint16(payload[pos+6 : pos+8])
			raw := payload[pos : pos+span]
			objects = append(objects, Object{
				Offset:          baseOffset + start,
				Length:          span,
				LengthFieldSize: ExtendedLengthPrefixSize,
				Extended:        true,
				ExtendedLength:  uint64(extendedLength),
				CodePoint:       codePoint,
				Raw:             raw,
				Content:         raw[ExtendedDDMHeaderSize:],
			})
			pos += span
			continue
		}

		span := shortLength
		if span < MinDDMObjectLength {
			return objects, protocolError(CodeObjectLengthLessThanFour, baseOffset+pos,
				"ordinary DDM LL must include LL and CP")
		}
		if span > cfg.MaxObjectLength {
			return objects, protocolError(CodeObjectLengthGreaterMaximum, baseOffset+pos,
				"DDM object exceeds configured maximum")
		}
		if span > len(payload)-pos {
			return objects, protocolError(CodeObjectLengthMismatch, baseOffset+pos,
				"DDM length crosses the enclosing DSS boundary")
		}

		codePoint := binary.BigEndian.Uint16(payload[pos+2 : pos+4])
		raw := payload[pos : pos+span]
		objects = append(objects, Object{
			Offset:          baseOffset + start,
			Length:          span,
			LengthFieldSize: 2,
			Extended:        false,
			CodePoint:       codePoint,
			Raw:             raw,
			Content:         raw[MinDDMObjectLength:],
		})
		pos += span
	}

	return objects, nil
}

// ParseDDM is a convenience wrapper for parsing the payload of one DSS frame.
func ParseDDM(payload []byte, options ...Option) ([]Object, error) {
	return ParseDDMObjects(payload, HeaderSize, configFromOptions(options))
}
