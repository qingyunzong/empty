package srtcodec

import "encoding/binary"

// ParsePacket decodes one SRT packet. Returned slices alias frame and remain
// valid as long as frame is not reused. It never panics on malformed input:
// every truncation, illegal type or layout violation is returned as an
// error wrapping ErrTruncated, ErrMalformed or ErrUnsupportedType.
func ParsePacket(frame []byte) (*Packet, error) {
	p := new(Packet)
	if err := parseInto(p, frame); err != nil {
		return nil, err
	}
	return p, nil
}

// DecodePacket is an alias of ParsePacket for callers that prefer the
// decode/encode naming pair.
func DecodePacket(frame []byte) (*Packet, error) {
	return ParsePacket(frame)
}

// parseInto decodes frame into the provided Packet without allocating the
// Packet itself. Sub-structures (handshake, ACK, data extension) are
// allocated only when present.
func parseInto(p *Packet, frame []byte) error {
	if len(frame) < HeaderSize {
		return ErrTruncated
	}
	// Fully reset so the storage can be reused across frames without
	// stale fields from a previous packet type leaking into this one.
	*p = Packet{}

	if frame[0]&0x80 == 0 {
		return parseData(p, frame)
	}
	return parseControl(p, frame)
}

func parseData(p *Packet, frame []byte) error {
	p.Type = PacketData
	// Bytes 0..3: sequence number (top bit clear for data packets).
	p.SeqNo = binary.BigEndian.Uint32(frame[0:4])
	// Bytes 4..7: PP (2 bits), order flag (1 bit), message number (29 bits).
	msgField := binary.BigEndian.Uint32(frame[4:8])
	p.Position = uint8(msgField >> 30)
	p.Order = msgField&0x04000000 != 0
	p.MessageNumber = msgField & 0x1FFFFFFF
	// Bytes 12..15: destination socket ID (bytes 8..11 are the timestamp).
	p.Socket = binary.BigEndian.Uint32(frame[12:16])

	// The SRT data-header layout has no explicit "extension present" bit:
	// libsrt only treats the leading words as an FEC extension when the
	// socket itself negotiated FEC. A stateless stream decoder cannot make
	// that distinction without misreading ordinary payload, so plain
	// parsing always treats post-header bytes as payload. Streams known to
	// carry data extensions decode them explicitly via ParseDataExtension.
	p.Payload = frame[HeaderSize:]
	return nil
}

// ParseDataExtension extracts the data-packet extension block from the
// post-header bytes of a FIRST or SOLO data packet. It is used by callers
// whose sockets negotiated data extensions (FEC); for ordinary streams the
// same bytes are simply payload. The returned extension and payload slices
// alias body.
func ParseDataExtension(position uint8, body []byte) (*DataExtension, []byte, error) {
	if position != PositionFirst && position != PositionSolo {
		return nil, nil, ErrMalformed
	}
	if len(body) < dataExtensionHeader+4 {
		return nil, nil, ErrTruncated
	}
	extType := binary.BigEndian.Uint16(body[0:2])
	extLen := binary.BigEndian.Uint16(body[2:4])
	if extType != DataExtFEC || extLen == 0 {
		return nil, nil, ErrMalformed
	}
	block := dataExtensionHeader + int(extLen)*4
	if block > len(body) {
		return nil, nil, ErrMalformed
	}
	return &DataExtension{
		Type:   extType,
		Length: extLen,
		Data:   body[dataExtensionHeader:block],
	}, body[block:], nil
}

func parseControl(p *Packet, frame []byte) error {
	first := binary.BigEndian.Uint32(frame[0:4])
	ctrlType := first & 0x7FFF
	p.SeqNo = binary.BigEndian.Uint32(frame[4:8])
	// Bytes 12..15: destination socket ID.
	p.Socket = binary.BigEndian.Uint32(frame[12:16])
	cif := frame[HeaderSize:]

	switch uint16(ctrlType) {
	case TypeHandshake:
		p.Type = PacketHandshake
		return parseHandshake(p, cif)
	case TypeKeepAlive:
		p.Type = PacketKeepAlive
		if len(cif) != 0 {
			return ErrMalformed
		}
		return nil
	case TypeACK:
		p.Type = PacketACK
		return parseACK(p, cif)
	case TypeNAK:
		p.Type = PacketNAK
		return parseNAK(p, cif)
	case TypeShutdown:
		p.Type = PacketShutdown
		if len(cif) != 0 {
			return ErrMalformed
		}
		return nil
	default:
		return ErrUnsupportedType
	}
}

func parseHandshake(p *Packet, cif []byte) error {
	if len(cif) < handshakeBaseCIF {
		return ErrTruncated
	}
	hs := &Handshake{
		Version:       binary.BigEndian.Uint32(cif[0:4]),
		ISN:           binary.BigEndian.Uint32(cif[4:8]),
		MTU:           binary.BigEndian.Uint32(cif[8:12]),
		FlowWindow:    binary.BigEndian.Uint32(cif[12:16]),
		HandshakeType: binary.BigEndian.Uint32(cif[16:20]),
		SocketID:      binary.BigEndian.Uint32(cif[20:24]),
		SynCookie:     binary.BigEndian.Uint32(cif[24:28]),
		PeerIP:        binary.BigEndian.Uint32(cif[28:32]),
	}
	// The peer address word splits into 16-bit port and reserved fields.
	peer := binary.BigEndian.Uint32(cif[32:36])
	hs.PeerPort = uint16(peer >> 16)
	hs.Reserved = uint16(peer)

	rest := cif[handshakeBaseCIF:]
	for len(rest) >= 4 {
		tlvType := binary.BigEndian.Uint16(rest[0:2])
		tlvLen := binary.BigEndian.Uint16(rest[2:4])
		if tlvType == 0 || tlvLen == 0 || tlvLen%4 != 0 {
			return ErrMalformed
		}
		tlvBlock := 4 + int(tlvLen)
		if tlvBlock > len(rest) {
			return ErrMalformed
		}
		hs.Extensions = append(hs.Extensions, HandshakeTLV{
			Type:   tlvType,
			Length: tlvLen,
			Value:  rest[4:tlvBlock],
		})
		rest = rest[tlvBlock:]
	}
	if len(rest) != 0 {
		// Trailing sub-word bytes: an extension header was cut in half.
		return ErrTruncated
	}
	p.Handshake = hs
	return nil
}

func parseACK(p *Packet, cif []byte) error {
	if len(cif) != ackCIFSize {
		if len(cif) < ackCIFSize {
			return ErrTruncated
		}
		return ErrMalformed
	}
	p.ACK = &ACKInfo{
		LastACKedSeq: binary.BigEndian.Uint32(cif[0:4]),
		RTT:          binary.BigEndian.Uint32(cif[4:8]),
		RTTVariance:  binary.BigEndian.Uint32(cif[8:12]),
		BufAvail:     binary.BigEndian.Uint32(cif[12:16]),
		RecvRate:     binary.BigEndian.Uint32(cif[16:20]),
		EstLinkCap:   binary.BigEndian.Uint32(cif[20:24]),
	}
	return nil
}

func parseNAK(p *Packet, cif []byte) error {
	if len(cif) == 0 {
		return ErrTruncated
	}
	if len(cif)%4 != 0 {
		return ErrMalformed
	}
	entries := make([]NAKRange, 0, len(cif)/4)
	var lastEnd uint32
	for i := 0; i < len(cif); i += 4 {
		word := binary.BigEndian.Uint32(cif[i : i+4])
		var entry NAKRange
		if word&0x80000000 != 0 {
			// Range marker: needs a following word.
			if i+4 >= len(cif) {
				return ErrTruncated
			}
			entry.First = word & 0x7FFFFFFF
			entry.Last = binary.BigEndian.Uint32(cif[i+4 : i+8])
			i += 4
		} else {
			entry.First = word
			entry.Last = word
		}
		if entry.First > entry.Last {
			// Inverted interval would corrupt retransmission decisions.
			return ErrMalformed
		}
		if len(entries) != 0 && entry.First <= lastEnd {
			// Entries must be strictly ascending and non-overlapping.
			return ErrMalformed
		}
		lastEnd = entry.Last
		entries = append(entries, entry)
	}
	p.NAK = entries
	return nil
}
