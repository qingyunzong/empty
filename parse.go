package ldp

import (
	"encoding/binary"
	"io"
)

// ParsePDU decodes exactly one complete PDU from data and fully validates
// its PDU, message and top-level TLV boundaries.  It returns
// ErrTrailingData when data contains another byte after the declared PDU.
// Use DecodeBytes or Decoder for concatenated TCP byte streams.
func ParsePDU(data []byte, options ...Option) (*PDU, error) {
	cfg, err := resolveConfig(options)
	if err != nil {
		return nil, err
	}
	pdu, consumed, err := parsePDU(data, 0, cfg)
	if err != nil {
		return nil, err
	}
	if consumed != len(data) {
		return nil, &ProtocolError{
			Kind:     ErrTrailingData,
			Stage:    "pdu",
			Offset:   consumed,
			Expected: consumed,
			Actual:   len(data),
			Detail:   "input slice must contain exactly one PDU",
		}
	}
	return pdu, nil
}

// ParsePDUs decodes every concatenated PDU in data.  A partial final PDU or
// any violated length chain stops parsing and returns the decoded prefix.
func ParsePDUs(data []byte, options ...Option) ([]*PDU, error) {
	cfg, err := resolveConfig(options)
	if err != nil {
		return nil, err
	}
	result := make([]*PDU, 0)
	position := 0
	for position < len(data) {
		pdu, consumed, parseErr := parsePDU(data[position:], position, cfg)
		if parseErr != nil {
			return result, parseErr
		}
		result = append(result, pdu)
		position += consumed
	}
	return result, nil
}

// DecodeBytes decodes all messages from a concatenated PDU byte slice.
// Message byte slices reference the input data.
func DecodeBytes(data []byte, options ...Option) ([]*Message, error) {
	pdus, err := ParsePDUs(data, options...)
	if err != nil {
		var messages []*Message
		for _, pdu := range pdus {
			messages = append(messages, pdu.Messages...)
		}
		return messages, err
	}
	messages := make([]*Message, 0)
	for _, pdu := range pdus {
		messages = append(messages, pdu.Messages...)
	}
	return messages, nil
}

// ParseTLVs decodes a complete TLV sequence.  body is normally a message's
// parameter region or a selected TLV Value.  Every TLV frame must fit exactly
// within body; recursive nesting is controlled through WithNestedTLVs.
func ParseTLVs(body []byte, options ...Option) ([]TLV, error) {
	cfg, err := resolveConfig(options)
	if err != nil {
		return nil, err
	}
	return parseTLVSequence(body, 0, cfg, 0)
}

// ParseMessage decodes exactly one standalone RFC 5036 message.  This is
// useful for protocol debug dumps that omit the enclosing PDU header.  For
// TCP LDP sessions use ParsePDU, Decoder or Scan.
func ParseMessage(data []byte, options ...Option) (*Message, error) {
	cfg, err := resolveConfig(options)
	if err != nil {
		return nil, err
	}
	if len(data) < messageHeaderSize {
		return nil, &ProtocolError{
			Kind:     ErrTruncated,
			Stage:    "message header",
			Offset:   len(data),
			Expected: messageHeaderSize,
			Actual:   len(data),
		}
	}
	messageLength := int(binary.BigEndian.Uint16(data[2:4]))
	frameSize := messageHeaderSize + messageLength
	if messageLength < messageLengthMinimum {
		return nil, lengthError(ErrBadMessageLength, "message length", 2,
			messageLengthMinimum, messageLength)
	}
	if len(data) < frameSize {
		return nil, &ProtocolError{
			Kind:     ErrTruncated,
			Stage:    "message",
			Offset:   len(data),
			Expected: frameSize,
			Actual:   len(data),
		}
	}
	message, next, err := parseMessageAt(data, 0, frameSize, cfg, 0)
	if err != nil {
		return message, err
	}
	if next != len(data) {
		return message, &ProtocolError{
			Kind:     ErrTrailingData,
			Stage:    "message",
			Offset:   next,
			Expected: next,
			Actual:   len(data),
			Detail:   "input slice must contain exactly one message",
		}
	}
	return message, nil
}

// ReadPDU reads and decodes one PDU from r.  io.EOF is returned only when
// no byte is available at a PDU boundary.
func ReadPDU(r io.Reader, options ...Option) (*PDU, error) {
	cfg, err := resolveConfig(options)
	if err != nil {
		return nil, err
	}
	var prefix [pduPrefixSize]byte
	n, readErr := io.ReadFull(r, prefix[:])
	if readErr != nil {
		if readErr == io.EOF && n == 0 {
			return nil, io.EOF
		}
		return nil, &ProtocolError{
			Kind:     ErrTruncated,
			Cause:    readErr,
			Stage:    "pdu header",
			Offset:   0,
			Expected: pduPrefixSize,
			Actual:   n,
			Detail:   "short PDU prefix",
		}
	}
	version := binary.BigEndian.Uint16(prefix[0:2])
	pduLength := int(binary.BigEndian.Uint16(prefix[2:4]))
	if version != Version1 {
		return nil, protocolError(ErrBadVersion, "pdu header", 0,
			"RFC 5036 version must be 1")
	}
	if pduLength < pduLengthMinimum {
		return nil, lengthError(ErrBadPDULength, "pdu length", 2,
			pduLengthMinimum, pduLength)
	}
	frameSize := pduPrefixSize + pduLength
	if frameSize > cfg.MaxPDUFrame {
		return nil, lengthError(ErrBadPDULength, "pdu length", 2,
			cfg.MaxPDUFrame-pduPrefixSize, pduLength)
	}
	raw := make([]byte, frameSize)
	copy(raw[:pduPrefixSize], prefix[:])
	if _, readErr := io.ReadFull(r, raw[pduPrefixSize:]); readErr != nil {
		return nil, &ProtocolError{
			Kind:     ErrTruncated,
			Cause:    readErr,
			Stage:    "pdu body",
			Offset:   pduPrefixSize,
			Expected: pduLength,
			Actual:   0,
			Detail:   "short PDU body",
		}
	}
	pdu, consumed, parseErr := parsePDU(raw, 0, cfg)
	if parseErr != nil {
		return nil, parseErr
	}
	if consumed != len(raw) {
		return nil, protocolError(ErrBadPDULength, "pdu", consumed,
			"internal PDU length mismatch")
	}
	return pdu, nil
}

func parsePDU(data []byte, baseOffset int, cfg Config) (*PDU, int, error) {
	if len(data) < pduPrefixSize {
		return nil, 0, &ProtocolError{
			Kind:     ErrTruncated,
			Stage:    "pdu header",
			Offset:   baseOffset + len(data),
			Expected: pduPrefixSize,
			Actual:   len(data),
			Detail:   "short PDU prefix",
		}
	}
	version := binary.BigEndian.Uint16(data[0:versionSize])
	pduLength := int(binary.BigEndian.Uint16(data[versionSize:pduPrefixSize]))
	if version != Version1 {
		return nil, 0, protocolError(ErrBadVersion, "pdu header",
			baseOffset, "RFC 5036 version must be 1")
	}
	if pduLength < pduLengthMinimum {
		return nil, 0, lengthError(ErrBadPDULength, "pdu length",
			baseOffset+versionSize, pduLengthMinimum, pduLength)
	}
	frameSize := pduPrefixSize + pduLength
	if frameSize > cfg.MaxPDUFrame {
		return nil, 0, lengthError(ErrBadPDULength, "pdu length",
			baseOffset+versionSize, cfg.MaxPDUFrame-pduPrefixSize, pduLength)
	}
	if len(data) < frameSize {
		return nil, 0, &ProtocolError{
			Kind:     ErrTruncated,
			Stage:    "pdu",
			Offset:   baseOffset + len(data),
			Expected: frameSize,
			Actual:   len(data),
			Detail:   "PDU length exceeds available bytes",
		}
	}
	raw := data[:frameSize]
	pdu := &PDU{
		Version:      version,
		Length:       uint16(pduLength),
		LabelSpaceID: binary.BigEndian.Uint16(raw[8:10]),
		Raw:          raw,
		Offset:       baseOffset,
	}
	copy(pdu.LDPIdentifier[:], raw[4:8])

	if err := validateMessageFrames(raw, pduFixedHeaderSize, frameSize, baseOffset); err != nil {
		return nil, 0, err
	}

	messageCapacity := (frameSize - pduFixedHeaderSize) / (messageHeaderSize + messageLengthMinimum)
	messages := make([]*Message, 0, messageCapacity)
	position := pduFixedHeaderSize
	for position < frameSize {
		message, next, err := parseMessageAt(raw, position, frameSize, cfg, baseOffset)
		if err != nil {
			return pdu, frameSize, err
		}
		messages = append(messages, message)
		position = next
	}
	pdu.Messages = messages
	return pdu, frameSize, nil
}

// validateMessageFrames walks only message headers and proves that the sum of
// self-declared message frame sizes is exactly the PDU message region.  This
// catches PDU/message length contradictions before TLV processing.
func validateMessageFrames(data []byte, start, end, baseOffset int) error {
	position := start
	for position < end {
		if end-position < messageHeaderSize {
			return &ProtocolError{
				Kind:     ErrTruncated,
				Stage:    "message header",
				Offset:   baseOffset + position,
				Expected: messageHeaderSize,
				Actual:   end - position,
				Detail:   "fewer than four message header bytes remain in PDU",
			}
		}
		messageLength := int(binary.BigEndian.Uint16(data[position+2 : position+4]))
		frameSize := messageHeaderSize + messageLength
		if messageLength < messageLengthMinimum {
			return lengthError(ErrBadMessageLength, "message length",
				baseOffset+position+2, messageLengthMinimum, messageLength)
		}
		if position+frameSize > end {
			return lengthError(ErrBadMessageLength, "message length",
				baseOffset+position+2, end-position-messageHeaderSize, messageLength)
		}
		position += frameSize
	}
	return nil
}

func parseMessageAt(data []byte, position, end int, cfg Config, baseOffset int) (*Message, int, error) {
	if end-position < messageHeaderSize {
		return nil, 0, &ProtocolError{
			Kind:     ErrTruncated,
			Stage:    "message header",
			Offset:   baseOffset + position,
			Expected: messageHeaderSize,
			Actual:   end - position,
		}
	}
	typeFlags := binary.BigEndian.Uint16(data[position : position+2])
	messageLength := int(binary.BigEndian.Uint16(data[position+2 : position+4]))
	frameSize := messageHeaderSize + messageLength
	if messageLength < messageLengthMinimum {
		return nil, 0, lengthError(ErrBadMessageLength, "message length",
			baseOffset+position+2, messageLengthMinimum, messageLength)
	}
	if position+frameSize > end {
		return nil, 0, lengthError(ErrBadMessageLength, "message length",
			baseOffset+position+2, end-position-messageHeaderSize, messageLength)
	}
	messageEnd := position + frameSize
	parameterStart := position + messageHeaderSize + messageIDSize
	message := &Message{
		Offset:     baseOffset + position,
		Raw:        data[position:messageEnd],
		TypeFlags:  typeFlags,
		Unknown:    typeFlags&MessageUnknownFlag != 0,
		Type:       typeFlags & MessageTypeMask,
		Length:     uint16(messageLength),
		MessageID:  binary.BigEndian.Uint32(data[position+4 : position+8]),
		Parameters: data[parameterStart:messageEnd],
	}

	tlvs, err := parseTLVSequence(message.Parameters, baseOffset+parameterStart, cfg, 0)
	if err != nil {
		return message, messageEnd, err
	}
	message.TLVs = tlvs

	if cfg.UnknownMessages == UnknownStrict && !message.Unknown && !isKnownMessageType(message.Type) {
		return message, messageEnd, &ProtocolError{
			Kind:   ErrUnknownMandatoryMessage,
			Stage:  "message type",
			Offset: message.Offset,
			Type:   message.Type,
			Detail: "unrecognized message code with U bit clear",
		}
	}
	return message, messageEnd, nil
}

func parseTLVSequence(body []byte, baseOffset int, cfg Config, depth int) ([]TLV, error) {
	// Every TLV consumes at least its four-byte header, so len(body)/4 is a
	// safe upper bound and avoids repeated growth on hot message paths.
	tlvs := make([]TLV, 0, len(body)/tlvHeaderSize)
	position := 0
	for position < len(body) {
		if len(body)-position < tlvHeaderSize {
			return nil, &ProtocolError{
				Kind:     ErrTruncated,
				Stage:    "TLV header",
				Offset:   baseOffset + position,
				Expected: tlvHeaderSize,
				Actual:   len(body) - position,
				Detail:   "fewer than four TLV header bytes remain",
			}
		}
		typeFlags := binary.BigEndian.Uint16(body[position : position+2])
		valueLength := int(binary.BigEndian.Uint16(body[position+2 : position+4]))
		frameSize := tlvHeaderSize + valueLength
		if position+frameSize > len(body) {
			return nil, lengthError(ErrBadTLVLength, "TLV length",
				baseOffset+position+2, len(body)-position-tlvHeaderSize, valueLength)
		}
		tlvEnd := position + frameSize
		tlv := TLV{
			Offset:    baseOffset + position,
			Raw:       body[position:tlvEnd],
			TypeFlags: typeFlags,
			Unknown:   typeFlags&TLVUnknownFlag != 0,
			Forward:   typeFlags&TLVForwardFlag != 0,
			Type:      typeFlags & TLVTypeMask,
			Length:    uint16(valueLength),
			Value:     body[position+tlvHeaderSize : tlvEnd],
		}

		if cfg.NestTLVs != nil && cfg.NestTLVs(&tlv, depth) {
			children, err := parseTLVSequence(tlv.Value, tlv.Offset+tlvHeaderSize, cfg, depth+1)
			if err != nil {
				return nil, err
			}
			tlv.Children = children
		}

		if cfg.UnknownTLVs == UnknownStrict && !tlv.Unknown && !isKnownTLVType(tlv.Type) {
			return nil, &ProtocolError{
				Kind:   ErrUnknownMandatoryTLV,
				Stage:  "TLV type",
				Offset: tlv.Offset,
				Type:   tlv.Type,
				Detail: "unrecognized TLV code with U bit clear",
			}
		}

		tlvs = append(tlvs, tlv)
		position = tlvEnd
	}
	return tlvs, nil
}
