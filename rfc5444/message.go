package rfc5444

import "encoding/binary"

// Encode serializes one complete RFC 5444 message, including msg-size.
func (m *Message) Encode() ([]byte, error) {
	if m == nil {
		return nil, parseErrorf("Message", 0, "%w: nil message", ErrInvalidMessageSize)
	}
	if m.AddressLength < 1 || m.AddressLength > MaxAddressLength {
		return nil, parseErrorf("Message header", 1,
			"%w: msg-addr-length encodes address length %d, must be in [1,16]",
			ErrInvalidAddress, m.AddressLength)
	}

	flags := byte(0)
	var optional []byte
	if m.HasOriginator {
		flags |= MessageFlagOriginator
		if len(m.Originator) != m.AddressLength {
			return nil, parseErrorf("Message orig-addr", 4,
				"%w: originator length %d, want %d", ErrInvalidAddress, len(m.Originator), m.AddressLength)
		}
		optional = append(optional, m.Originator...)
	}
	if m.HasHopLimit {
		flags |= MessageFlagHopLimit
		optional = append(optional, m.HopLimit)
	}
	if m.HasHopCount {
		flags |= MessageFlagHopCount
		optional = append(optional, m.HopCount)
	}
	if m.HasSequenceNumber {
		flags |= MessageFlagSequence
		optional = appendUint16(optional, m.SequenceNumber)
	}

	messageTLVBlock, err := EncodeTLVBlock(m.TLVs, TLVKindMessage, 0)
	if err != nil {
		return nil, wrapParseError("Message TLV block", 0, err)
	}

	var addressData []byte
	for i, block := range m.AddressBlocks {
		if block == nil {
			return nil, parseErrorf("AddressBlock", 0, "%w: nil address block %d", ErrInvalidAddress, i)
		}
		blockBytes, err := block.Encode()
		if err != nil {
			return nil, wrapParseError("AddressBlock", 0, err)
		}
		blockTLVBytes, err := EncodeTLVBlock(block.TLVs, TLVKindAddress, len(block.Objects))
		if err != nil {
			return nil, wrapParseError("Address Block TLV", 0, err)
		}
		addressData = append(addressData, blockBytes...)
		addressData = append(addressData, blockTLVBytes...)
	}

	messageSize := 4 + len(optional) + len(messageTLVBlock) + len(addressData)
	if messageSize > int(^uint16(0)) {
		return nil, parseErrorf("Message", 2, "%w: msg-size %d exceeds 65535", ErrTooLarge, messageSize)
	}

	out := make([]byte, 0, messageSize)
	out = append(out, m.Type)
	out = append(out, flags|byte(m.AddressLength-1))
	out = appendUint16(out, uint16(messageSize))
	out = append(out, optional...)
	out = append(out, messageTLVBlock...)
	out = append(out, addressData...)
	return out, nil
}

// DecodeMessage parses exactly one message from data. Any trailing octets are
// rejected; Packet parsing uses the internal bounded parser instead.
func DecodeMessage(data []byte) (*Message, error) {
	message, consumed, err := parseMessage(data)
	if err != nil {
		return nil, err
	}
	if consumed != len(data) {
		return nil, parseErrorf("Message", consumed,
			"%w: %d trailing octets after msg-size boundary", ErrInvalidMessageSize, len(data)-consumed)
	}
	return message, nil
}

// ParseMessage is an alias for DecodeMessage.
func ParseMessage(data []byte) (*Message, error) { return DecodeMessage(data) }

func parseMessage(data []byte) (*Message, int, error) {
	if len(data) < 4 {
		return nil, 0, parseErrorf("Message header", 0, "%w: need msg-type, msg-flags, and msg-size", ErrTruncated)
	}

	messageType := data[0]
	flagByte := data[1]
	messageFlags := flagByte & 0xf0
	addressLength := int(flagByte&MessageAddressLengthMask) + 1
	messageSize := int(binary.BigEndian.Uint16(data[2:4]))
	if messageSize < 4 {
		return nil, 2, parseErrorf("Message header", 2, "%w: msg-size %d is smaller than fixed header",
			ErrInvalidMessageSize, messageSize)
	}
	if messageSize > len(data) {
		return nil, 2, parseErrorf("Message header", 2,
			"%w: msg-size %d exceeds available %d octets", ErrInvalidMessageSize, messageSize, len(data))
	}

	messageData := data[:messageSize]
	message := &Message{
		Type:          messageType,
		AddressLength: addressLength,
		Size:          messageSize,
	}

	offset := 4
	if messageFlags&MessageFlagOriginator != 0 {
		if offset+addressLength > messageSize {
			return nil, offset, parseErrorf("msg-orig-addr", offset,
				"%w: need %d octets", ErrTruncated, addressLength)
		}
		message.HasOriginator = true
		message.Originator = copyBytes(messageData[offset : offset+addressLength])
		offset += addressLength
	}
	if messageFlags&MessageFlagHopLimit != 0 {
		if offset+1 > messageSize {
			return nil, offset, parseErrorf("msg-hop-limit", offset, "%w: need 1 octet", ErrTruncated)
		}
		message.HasHopLimit = true
		message.HopLimit = messageData[offset]
		offset++
	}
	if messageFlags&MessageFlagHopCount != 0 {
		if offset+1 > messageSize {
			return nil, offset, parseErrorf("msg-hop-count", offset, "%w: need 1 octet", ErrTruncated)
		}
		message.HasHopCount = true
		message.HopCount = messageData[offset]
		offset++
	}
	if messageFlags&MessageFlagSequence != 0 {
		if offset+2 > messageSize {
			return nil, offset, parseErrorf("msg-seq-num", offset, "%w: need 2 octets", ErrTruncated)
		}
		message.HasSequenceNumber = true
		message.SequenceNumber = binary.BigEndian.Uint16(messageData[offset:])
		offset += 2
	}

	tlvBlock, tlvConsumed, err := DecodeTLVBlock(messageData[offset:], TLVKindMessage, 0)
	if err != nil {
		return nil, offset, err
	}
	message.TLVs = tlvBlock.TLVs
	offset += tlvConsumed

	for offset < messageSize {
		block, blockConsumed, err := parseAddressBlock(messageData[offset:], addressLength)
		if err != nil {
			return nil, offset, err
		}
		offset += blockConsumed

		addressTLVBlock, tlvConsumed, err := DecodeTLVBlock(
			messageData[offset:], TLVKindAddress, len(block.Objects))
		if err != nil {
			return nil, offset, err
		}
		block.TLVs = addressTLVBlock.TLVs
		offset += tlvConsumed
		message.AddressBlocks = append(message.AddressBlocks, block)
	}

	if offset != messageSize {
		return nil, offset, parseErrorf("Message", offset,
			"%w: parsed %d of msg-size %d octets", ErrInvalidMessageSize, offset, messageSize)
	}
	return message, messageSize, nil
}
