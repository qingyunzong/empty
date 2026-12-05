package rfc5444

// Encode serializes a complete RFC 5444 packet.
func (p *Packet) Encode() ([]byte, error) {
	if p == nil {
		return nil, parseErrorf("Packet", 0, "%w: nil packet", ErrInvalidVersion)
	}
	if p.Version != Version0 {
		return nil, parseErrorf("Packet header", 0, "%w: version %d is not 0", ErrInvalidVersion, p.Version)
	}

	flags := byte(0)
	if p.HasSequenceNumber {
		flags |= PacketFlagSequence
	}
	if p.HasTLVBlock || len(p.TLVs) > 0 {
		flags |= PacketFlagTLV
	}

	out := []byte{(p.Version&0x0f)<<4 | flags}
	if p.HasSequenceNumber {
		out = appendUint16(out, p.SequenceNumber)
	}
	if p.HasTLVBlock || len(p.TLVs) > 0 {
		packetTLVs, err := EncodeTLVBlock(p.TLVs, TLVKindPacket, 0)
		if err != nil {
			return nil, wrapParseError("Packet TLV block", 0, err)
		}
		out = append(out, packetTLVs...)
	}

	for i, message := range p.Messages {
		if message == nil {
			return nil, parseErrorf("Message", 0, "%w: nil message %d", ErrInvalidMessageSize, i)
		}
		encoded, err := message.Encode()
		if err != nil {
			return nil, wrapParseError("Message", 0, err)
		}
		out = append(out, encoded...)
	}
	return out, nil
}

// DecodePacket parses a complete RFC 5444 packet and all of its messages.
func DecodePacket(data []byte) (*Packet, error) {
	if len(data) < 1 {
		return nil, parseErrorf("Packet header", 0, "%w: empty packet", ErrTruncated)
	}
	if data[0]&0xf0 != 0 {
		return nil, parseErrorf("Packet header", 0, "%w: version nibble 0x%x is not zero",
			ErrInvalidVersion, data[0]>>4)
	}

	packet := &Packet{Version: Version0}
	flags := data[0] & 0x0f
	offset := 1

	if flags&PacketFlagSequence != 0 {
		if offset+2 > len(data) {
			return nil, parseErrorf("pkt-seq-num", offset, "%w: need 2 octets", ErrTruncated)
		}
		packet.HasSequenceNumber = true
		packet.SequenceNumber = uint16(data[offset])<<8 | uint16(data[offset+1])
		offset += 2
	}

	if flags&PacketFlagTLV != 0 {
		tlvBlock, consumed, err := DecodeTLVBlock(data[offset:], TLVKindPacket, 0)
		if err != nil {
			return nil, err
		}
		packet.HasTLVBlock = true
		packet.TLVs = tlvBlock.TLVs
		offset += consumed
	}

	for offset < len(data) {
		message, consumed, err := parseMessage(data[offset:])
		if err != nil {
			return nil, err
		}
		packet.Messages = append(packet.Messages, message)
		offset += consumed
	}

	return packet, nil
}

// ParsePacket is an alias for DecodePacket.
func ParsePacket(data []byte) (*Packet, error) { return DecodePacket(data) }
