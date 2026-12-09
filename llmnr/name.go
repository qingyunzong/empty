package llmnr

// parseName decodes a possibly compressed LLMNR name starting at start.
// It validates every label length, the 255-octet wire limit, compression
// pointer bounds and guarantees an acyclic label chain. The returned offset
// is the position immediately after the name (after the first pointer).
func (d *Decoder) parseName(packet []byte, start int, msg *Message, out *Name) (int, error) {
	limit := d.nameLimit()
	nameStart := len(msg.nameBuf)
	lensStart := len(msg.lensBuf)

	position := start
	wireLen := 0
	hops := 0
	pointerSeen := false
	var afterName int

	for {
		if position >= len(packet) {
			rollbackName(msg, nameStart, lensStart)
			return 0, ErrTruncated
		}
		length := int(packet[position])

		switch {
		case length == 0:
			// Root label terminates the chain.
			position++
			if !pointerSeen {
				afterName = position
			}
			out.Labels = msg.nameBuf[nameStart:]
			out.Lens = msg.lensBuf[lensStart:]
			return afterName, nil

		case length&0xC0 == 0xC0:
			// Compression pointer: two octets, 14-bit offset.
			if position+1 >= len(packet) {
				rollbackName(msg, nameStart, lensStart)
				return 0, ErrPointerOutOfBounds
			}
			pointer := int(beUint16(packet[position:position+2])) & pointerMask
			if !pointerSeen {
				afterName = position + 2
				pointerSeen = true
			}
			hops++
			if hops > maxPointerHops {
				rollbackName(msg, nameStart, lensStart)
				return 0, ErrPointerCycle
			}
			if pointer < HeaderLen {
				rollbackName(msg, nameStart, lensStart)
				return 0, ErrPointerOutOfBounds
			}
			// A pointer may only address an earlier name in the packet,
			// which simultaneously bounds it and forbids cycles.
			if pointer >= position {
				rollbackName(msg, nameStart, lensStart)
				if pointer >= len(packet) {
					return 0, ErrPointerOutOfBounds
				}
				return 0, ErrPointerForward
			}
			if pointer >= len(packet) {
				rollbackName(msg, nameStart, lensStart)
				return 0, ErrPointerOutOfBounds
			}
			position = pointer

		case length&0xC0 != 0:
			// 0x40 (extended labels) and 0x80 are reserved on the wire.
			rollbackName(msg, nameStart, lensStart)
			return 0, ErrReservedLabelType

		default:
			// Standard 1..63 octet label.
			if length > MaxLabelLen {
				rollbackName(msg, nameStart, lensStart)
				return 0, ErrLabelTooLong
			}
			wireLen += length + 1
			if wireLen+1 > limit {
				rollbackName(msg, nameStart, lensStart)
				return 0, ErrNameTooLong
			}
			labelEnd := position + 1 + length
			if labelEnd > len(packet) {
				rollbackName(msg, nameStart, lensStart)
				return 0, ErrTruncated
			}
			msg.nameBuf = append(msg.nameBuf, packet[position+1:labelEnd]...)
			msg.lensBuf = append(msg.lensBuf, uint8(length))
			position = labelEnd
		}
	}
}

func rollbackName(msg *Message, nameStart, lensStart int) {
	msg.nameBuf = msg.nameBuf[:nameStart]
	msg.lensBuf = msg.lensBuf[:lensStart]
}

func (d *Decoder) nameLimit() int {
	if d.config.MaxNameLen > 0 {
		return d.config.MaxNameLen
	}
	return MaxNameLen
}

// NewName constructs a validated Name from its labels. With no arguments it
// returns the root name. Empty labels, labels over 63 octets and names over
// 255 octets are rejected. The returned Name owns a private copy.
func NewName(labels ...[]byte) (Name, error) {
	wireLen := 1
	for _, label := range labels {
		if len(label) == 0 {
			return Name{}, ErrNameEmpty
		}
		if len(label) > MaxLabelLen {
			return Name{}, ErrLabelTooLong
		}
		wireLen += len(label) + 1
		if wireLen > MaxNameLen {
			return Name{}, ErrNameTooLong
		}
	}

	name := Name{
		Labels: make([]byte, 0, wireLen),
		Lens:   make([]uint8, 0, len(labels)),
	}
	for _, label := range labels {
		name.Labels = append(name.Labels, label...)
		name.Lens = append(name.Lens, uint8(len(label)))
	}
	return name, nil
}

// MustName builds a Name and panics if the labels are invalid. It is intended
// for compile-time known test literals only.
func MustName(labels ...string) Name {
	parts := make([][]byte, len(labels))
	for i, label := range labels {
		parts[i] = []byte(label)
	}
	name, err := NewName(parts...)
	if err != nil {
		panic(err)
	}
	return name
}
