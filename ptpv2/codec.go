package ptpv2

import (
	"encoding/binary"
	"fmt"
)

// DecodeMessage decodes one complete PTPv2 frame. The returned TLV values
// are independent copies.
func DecodeMessage(data []byte, options ...Option) (*Message, error) {
	cfg := defaultConfigInstance
	if len(options) > 0 {
		var err error
		cfg, err = applyOptions(options)
		if err != nil {
			return nil, err
		}
	}
	return decodeFrame(data, 0, cfg)
}

// Decode is a convenience alias for DecodeMessage with the default policy.
func Decode(data []byte) (*Message, error) {
	return DecodeMessage(data)
}

func decodeFrame(data []byte, baseOffset int64, cfg config) (*Message, error) {
	if len(data) < HeaderSize {
		return nil, parseError(KindHeaderTooShort, baseOffset, ErrHeaderTooShort,
			fmt.Sprintf("common header requires %d octets, input has %d", HeaderSize, len(data)))
	}

	declaredLength := int(binary.BigEndian.Uint16(data[2:4]))
	if declaredLength < HeaderSize {
		return nil, parseError(KindLengthConflict, baseOffset, ErrLengthConflict,
			fmt.Sprintf("messageLength=%d is smaller than common header size %d", declaredLength, HeaderSize))
	}
	if declaredLength > cfg.maxFrameSize {
		return nil, parseError(KindLengthConflict, baseOffset, ErrLengthConflict,
			fmt.Sprintf("messageLength=%d exceeds configured MaxFrameSize=%d", declaredLength, cfg.maxFrameSize))
	}
	if len(data) < declaredLength {
		return nil, parseError(KindTruncated, baseOffset, ErrTruncated,
			fmt.Sprintf("declared length=%d but available frame bytes=%d", declaredLength, len(data)))
	}

	versionOctet := data[1]
	versionMajor := versionOctet & 0x0F
	versionMinor := versionOctet >> 4
	if versionMajor != PTPVersion2 || !valueAllowed(cfg.allowedMinorVersions, versionMinor) {
		return nil, parseError(KindInvalidVersion, baseOffset, ErrInvalidVersion,
			fmt.Sprintf("version octet=0x%02x (major=%d, minor=%d); supported major=2 and configured minors",
				versionOctet, versionMajor, versionMinor))
	}

	transportSpecific := data[0] >> 4
	messageType := MessageType(data[0] & 0x0F)
	if !valueAllowed(cfg.allowedTransport, transportSpecific) {
		return nil, parseError(KindInvalidTransportSpecific, baseOffset, ErrInvalidTransport,
			fmt.Sprintf("transportSpecific=%d is not allowed by policy", transportSpecific))
	}
	if !valueAllowed(cfg.allowedDomains, data[4]) {
		return nil, parseError(KindInvalidDomain, baseOffset, ErrInvalidDomain,
			fmt.Sprintf("domainNumber=%d is not allowed by policy", data[4]))
	}

	minimumTotalSize, supported := messageType.MinimumTotalSize()
	if !supported {
		return nil, parseError(KindUnsupportedMessageType, baseOffset, ErrUnsupportedType,
			fmt.Sprintf("message type %s (0x%x) is not supported by this audit codec", messageType, uint8(messageType)))
	}
	if declaredLength < minimumTotalSize {
		return nil, parseError(KindBodyTooShort, baseOffset, ErrBodyTooShort,
			fmt.Sprintf("%s requires at least %d octets, messageLength=%d",
				messageType, minimumTotalSize, declaredLength))
	}

	message := &Message{}
	header := &message.Header
	header.TransportSpecific = transportSpecific
	header.Type = messageType
	header.Version = versionMajor
	header.MinorVersion = versionMinor
	header.MessageLength = uint16(declaredLength)
	header.DomainNumber = data[4]
	header.ReservedOctet5 = data[5]
	header.Flags = binary.BigEndian.Uint16(data[6:8])
	header.CorrectionField = int64(binary.BigEndian.Uint64(data[8:16]))
	copy(header.Reserved16[:], data[16:20])
	header.SourcePort.ClockIdentity = ClockIdentity(data[20:28])
	header.SourcePort.PortNumber = binary.BigEndian.Uint16(data[28:30])
	header.SequenceID = binary.BigEndian.Uint16(data[30:32])
	header.ControlField = data[32]
	header.LogMessageInterval = int8(data[33])

	switch messageType {
	case MessageSync:
		message.OriginTimestamp = decodeTimestamp(data[34 : HeaderSize+TimestampSize])
	case MessageDelayReq:
		message.OriginTimestamp = decodeTimestamp(data[34 : HeaderSize+TimestampSize])
	case MessageFollowUp:
		message.PreciseOriginTimestamp = decodeTimestamp(data[34 : HeaderSize+TimestampSize])
	case MessageDelayResp:
		message.ReceiveTimestamp = decodeTimestamp(data[34 : HeaderSize+TimestampSize])
		message.RequestingPortIdentity = decodePortIdentity(data[HeaderSize+TimestampSize : HeaderSize+TimestampSize+PortIdentitySize])
	case MessageAnnounce:
		message.Announce = decodeAnnounceBody(data[HeaderSize : HeaderSize+AnnounceBodySize])
	}

	tlvRegion := data[minimumTotalSize:declaredLength]
	if err := decodeTLVChain(tlvRegion, baseOffset+int64(minimumTotalSize), cfg, &message.TLVs); err != nil {
		return nil, err
	}
	return message, nil
}

func decodeTLVChain(region []byte, regionOffset int64, cfg config, tlvList *[]TLV) error {
	position := 0
	for position < len(region) {
		if len(region)-position < TLVHeaderSize {
			return parseError(KindTLVTruncated, regionOffset+int64(position), ErrTLV,
				fmt.Sprintf("only %d octets remain for a TLV header", len(region)-position))
		}

		tlvOffset := regionOffset + int64(position)
		tlvType := binary.BigEndian.Uint16(region[position : position+2])
		valueLength := int(binary.BigEndian.Uint16(region[position+2 : position+4]))
		tlvTotalSize := TLVHeaderSize + valueLength
		remaining := len(region) - position

		if tlvTotalSize > remaining {
			return parseError(KindTLVOutOfBounds, tlvOffset, ErrTLV,
				fmt.Sprintf("TLV type=0x%04x lengthField=%d needs %d octets but chain has %d",
					tlvType, valueLength, tlvTotalSize, remaining))
		}
		if cfg.requireEvenTLV && valueLength%2 != 0 {
			return parseError(KindTLVOddLength, tlvOffset, ErrTLV,
				fmt.Sprintf("TLV type=0x%04x has odd lengthField=%d", tlvType, valueLength))
		}

		value := make([]byte, valueLength)
		copy(value, region[position+TLVHeaderSize:position+tlvTotalSize])
		*tlvList = append(*tlvList, TLV{Type: tlvType, Value: value})
		position += tlvTotalSize
	}
	return nil
}

// MessageEncodedSize returns the exact number of octets AppendMessage writes.
func MessageEncodedSize(message *Message, options ...Option) (int, error) {
	cfg, err := applyOptions(options)
	if err != nil {
		return 0, err
	}
	return messageEncodedSize(message, cfg)
}

func messageEncodedSize(message *Message, cfg config) (int, error) {
	if message == nil {
		return 0, parseError(KindEncode, 0, ErrEncode, "message is nil")
	}

	size := HeaderSize
	switch message.Header.Type {
	case MessageSync, MessageDelayReq, MessageFollowUp:
		size += TimestampSize
	case MessageDelayResp:
		size += TimestampSize + PortIdentitySize
	case MessageAnnounce:
		size += AnnounceBodySize
	default:
		return 0, parseError(KindEncode, 0, ErrUnsupportedType,
			fmt.Sprintf("cannot encode unsupported message type %s", message.Header.Type))
	}

	for index := range message.TLVs {
		tlv := &message.TLVs[index]
		if len(tlv.Value) > MaxWireLength-TLVHeaderSize {
			return 0, parseError(KindEncode, 0, ErrEncode,
				fmt.Sprintf("TLV %d value length %d exceeds uint16", index, len(tlv.Value)))
		}
		if cfg.requireEvenTLV && len(tlv.Value)%2 != 0 {
			return 0, parseError(KindTLVOddLength, 0, ErrTLV,
				fmt.Sprintf("TLV type=0x%04x has odd value length %d", tlv.Type, len(tlv.Value)))
		}
		size += tlv.Size()
	}
	if size > MaxWireLength {
		return 0, parseError(KindEncode, 0, ErrEncode,
			fmt.Sprintf("encoded message size %d exceeds uint16 maximum %d", size, MaxWireLength))
	}
	return size, nil
}

// EncodeMessage encodes one supported message as a complete PTPv2 frame.
// The header MessageLength is set to the computed exact frame size.
func EncodeMessage(message *Message) ([]byte, error) {
	return AppendMessage(nil, message)
}

// Encode encodes a message with the default policy.
func Encode(message *Message) ([]byte, error) {
	return EncodeMessage(message)
}

// EncodeMessageWithOptions encodes using the supplied policy options.
func EncodeMessageWithOptions(message *Message, options ...Option) ([]byte, error) {
	cfg, err := applyOptions(options)
	if err != nil {
		return nil, err
	}
	return appendMessage(nil, message, cfg)
}

// AppendMessage appends the encoded frame to dst and returns the extended
// slice. It is useful for high-throughput stream construction.
func AppendMessage(dst []byte, message *Message) ([]byte, error) {
	return appendMessage(dst, message, defaultConfigInstance)
}

func appendMessage(dst []byte, message *Message, cfg config) ([]byte, error) {
	size, err := messageEncodedSize(message, cfg)
	if err != nil {
		return dst, err
	}
	if message == nil {
		return dst, parseError(KindEncode, 0, ErrEncode, "message is nil")
	}

	versionMajor := message.Header.Version
	versionMinor := message.Header.MinorVersion
	if versionMajor == 0 && versionMinor == 0 {
		versionMajor = PTPVersion2
	}
	if versionMajor != PTPVersion2 || !valueAllowed(cfg.allowedMinorVersions, versionMinor) {
		return dst, parseError(KindInvalidVersion, 0, ErrInvalidVersion,
			fmt.Sprintf("cannot encode version major=%d minor=%d", versionMajor, versionMinor))
	}
	if !valueAllowed(cfg.allowedTransport, message.Header.TransportSpecific) {
		return dst, parseError(KindInvalidTransportSpecific, 0, ErrInvalidTransport,
			fmt.Sprintf("transportSpecific=%d is not allowed by policy", message.Header.TransportSpecific))
	}
	if !valueAllowed(cfg.allowedDomains, message.Header.DomainNumber) {
		return dst, parseError(KindInvalidDomain, 0, ErrInvalidDomain,
			fmt.Sprintf("domainNumber=%d is not allowed by policy", message.Header.DomainNumber))
	}

	var header [HeaderSize]byte
	header[0] = (message.Header.TransportSpecific&0x0F)<<4 | uint8(message.Header.Type)&0x0F
	header[1] = byte(versionMinor&0x0F)<<4 | versionMajor&0x0F
	binary.BigEndian.PutUint16(header[2:4], uint16(size))
	header[4] = message.Header.DomainNumber
	header[5] = message.Header.ReservedOctet5
	binary.BigEndian.PutUint16(header[6:8], message.Header.Flags)
	binary.BigEndian.PutUint64(header[8:16], uint64(message.Header.CorrectionField))
	copy(header[16:20], message.Header.Reserved16[:])
	copy(header[20:28], message.Header.SourcePort.ClockIdentity[:])
	binary.BigEndian.PutUint16(header[28:30], message.Header.SourcePort.PortNumber)
	binary.BigEndian.PutUint16(header[30:32], message.Header.SequenceID)
	header[32] = message.Header.ControlField
	header[33] = byte(message.Header.LogMessageInterval)

	out := append(dst, header[:]...)
	switch message.Header.Type {
	case MessageSync:
		out = appendTimestamp(out, message.OriginTimestamp)
	case MessageDelayReq:
		out = appendTimestamp(out, message.OriginTimestamp)
	case MessageFollowUp:
		out = appendTimestamp(out, message.PreciseOriginTimestamp)
	case MessageDelayResp:
		out = appendTimestamp(out, message.ReceiveTimestamp)
		out = appendPortIdentity(out, message.RequestingPortIdentity)
	case MessageAnnounce:
		out = appendAnnounceBody(out, message.Announce)
	}

	for index := range message.TLVs {
		tlv := message.TLVs[index]
		var tlvHeader [TLVHeaderSize]byte
		binary.BigEndian.PutUint16(tlvHeader[0:2], tlv.Type)
		binary.BigEndian.PutUint16(tlvHeader[2:4], uint16(len(tlv.Value)))
		out = append(out, tlvHeader[:]...)
		out = append(out, tlv.Value...)
	}
	return out, nil
}
