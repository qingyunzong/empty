package llmnr

import "errors"

// Marshal serializes msg without name compression. This is the safe form for
// multicast LLMNR. Header section counts are regenerated from the slices.
func Marshal(msg *Message) ([]byte, error) {
	return marshal(msg, false)
}

// MarshalCompressed serializes msg using DNS name compression, which is only
// permitted for unicast LLMNR responses.
func MarshalCompressed(msg *Message) ([]byte, error) {
	return marshal(msg, true)
}

func marshal(msg *Message, compress bool) ([]byte, error) {
	if msg == nil {
		return nil, errors.New("llmnr: cannot marshal nil message")
	}
	if err := Validate(msg); err != nil {
		return nil, err
	}

	size := HeaderLen
	for i := range msg.Questions {
		size += msg.Questions[i].Name.WireLen() + 4
	}
	for _, records := range [][]ResourceRecord{msg.Answers, msg.Authority, msg.Additional} {
		for i := range records {
			size += records[i].Name.WireLen() + 10 + len(records[i].RData)
		}
	}

	buf := make([]byte, HeaderLen, size)
	putBeUint16(buf[0:2], msg.Header.ID)
	putBeUint16(buf[2:4], uint16(msg.Header.Flags))
	putBeUint16(buf[4:6], uint16(len(msg.Questions)))
	putBeUint16(buf[6:8], uint16(len(msg.Answers)))
	putBeUint16(buf[8:10], uint16(len(msg.Authority)))
	putBeUint16(buf[10:12], uint16(len(msg.Additional)))

	compressor := newCompressor(compress)

	for i := range msg.Questions {
		var err error
		buf, err = compressor.appendName(buf, msg.Questions[i].Name)
		if err != nil {
			return nil, err
		}
		buf = appendBeUint16(buf, msg.Questions[i].Type)
		buf = appendBeUint16(buf, msg.Questions[i].Class)
	}

	appendRecords := func(records []ResourceRecord) error {
		for i := range records {
			var err error
			buf, err = compressor.appendName(buf, records[i].Name)
			if err != nil {
				return err
			}
			buf = appendBeUint16(buf, records[i].Type)
			buf = appendBeUint16(buf, records[i].Class)
			buf = appendBeUint32(buf, records[i].TTL)
			if len(records[i].RData) > 0xFFFF {
				return ErrRDataOutOfBounds
			}
			buf = appendBeUint16(buf, uint16(len(records[i].RData)))
			buf = append(buf, records[i].RData...)
		}
		return nil
	}

	if err := appendRecords(msg.Answers); err != nil {
		return nil, err
	}
	if err := appendRecords(msg.Authority); err != nil {
		return nil, err
	}
	if err := appendRecords(msg.Additional); err != nil {
		return nil, err
	}
	return buf, nil
}

// Validate verifies structural and RFC 4795 constraints independently of
// decoding. Section counts are recomputed by Marshal and are not checked.
func Validate(msg *Message) error {
	if msg == nil {
		return errors.New("llmnr: nil message")
	}
	header := msg.Header
	header.QDCount = uint16(len(msg.Questions))
	header.ANCount = uint16(len(msg.Answers))
	header.NSCount = uint16(len(msg.Authority))
	header.ARCount = uint16(len(msg.Additional))
	if err := validateFlags(header, Config{Strict: true}); err != nil {
		return err
	}
	if err := validateCounts(header, Config{Strict: true}); err != nil {
		return err
	}

	validateName := func(name Name) error {
		offset := 0
		wireLen := 1
		for _, labelLen := range name.Lens {
			if labelLen == 0 {
				return ErrNameEmpty
			}
			if int(labelLen) > MaxLabelLen {
				return ErrLabelTooLong
			}
			if offset+int(labelLen) > len(name.Labels) {
				return ErrBadName
			}
			wireLen += int(labelLen) + 1
			offset += int(labelLen)
		}
		if offset != len(name.Labels) {
			return ErrBadName
		}
		if wireLen > MaxNameLen {
			return ErrNameTooLong
		}
		return nil
	}

	for i := range msg.Questions {
		if err := validateName(msg.Questions[i].Name); err != nil {
			return err
		}
	}
	for _, records := range [][]ResourceRecord{msg.Answers, msg.Authority, msg.Additional} {
		for i := range records {
			if err := validateName(records[i].Name); err != nil {
				return err
			}
		}
	}
	return nil
}

// compressor implements RFC 1035 name compression. When disabled it emits
// plain labels and never stores offsets.
type compressor struct {
	enabled bool
	offsets map[string]int
}

func newCompressor(enabled bool) compressor {
	c := compressor{enabled: enabled}
	if enabled {
		c.offsets = make(map[string]int)
	}
	return c
}

func (c compressor) appendName(buf []byte, name Name) ([]byte, error) {
	if !c.enabled {
		return appendPlainName(buf, name), nil
	}

	offset := 0
	for labelIndex := 0; labelIndex < len(name.Lens); labelIndex++ {
		suffix := nameSuffixKey(name, labelIndex, offset)
		if pointer, ok := c.offsets[suffix]; ok && pointer <= pointerMask {
			return appendBeUint16(buf, 0xC000|uint16(pointer)), nil
		}
		if len(buf) > pointerMask {
			return appendPlainName(buf, name), nil
		}
		c.offsets[suffix] = len(buf)

		labelLen := int(name.Lens[labelIndex])
		buf = append(buf, byte(labelLen))
		buf = append(buf, name.Labels[offset:offset+labelLen]...)
		offset += labelLen
	}
	return append(buf, 0), nil
}

func appendPlainName(buf []byte, name Name) []byte {
	offset := 0
	for _, labelLen := range name.Lens {
		buf = append(buf, labelLen)
		buf = append(buf, name.Labels[offset:offset+int(labelLen)]...)
		offset += int(labelLen)
	}
	return append(buf, 0)
}

func nameSuffixKey(name Name, labelIndex, offset int) string {
	return string(name.Lens[labelIndex:]) + "/" + string(name.Labels[offset:])
}
