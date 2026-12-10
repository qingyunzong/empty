package ldp

import (
	"encoding/binary"
	"errors"
	"fmt"
	"io"
)

// EncodePDU serializes one PDU using RFC 5036 big-endian wire encoding.  The
// declared length fields are computed from the structured values and checked
// against their 16-bit limits.
func EncodePDU(pdu *PDU) ([]byte, error) {
	return AppendPDU(nil, pdu)
}

// AppendPDU appends one encoded PDU to dst and returns the extended slice.
func AppendPDU(dst []byte, pdu *PDU) ([]byte, error) {
	if pdu == nil {
		return nil, errors.New("ldp: cannot encode nil PDU")
	}
	version := pdu.Version
	if version == 0 {
		version = Version1
	}
	if version != Version1 {
		return nil, fmt.Errorf("%w: version must be 1, got %d", ErrBadVersion, version)
	}

	pduLength := pduLengthMinimum
	messageSizes := make([]int, len(pdu.Messages))
	for index, message := range pdu.Messages {
		size, err := MessageEncodedSize(message)
		if err != nil {
			return nil, err
		}
		messageSizes[index] = size
		pduLength += size
	}
	if pduLength > maxUint16 {
		return nil, fmt.Errorf("%w: PDU Length value %d exceeds %d",
			ErrEncodedLengthOverflow, pduLength, maxUint16)
	}

	frameSize := pduPrefixSize + pduLength
	start := len(dst)
	dst = append(dst, make([]byte, frameSize)...)
	pos := start
	binary.BigEndian.PutUint16(dst[pos:pos+versionSize], version)
	binary.BigEndian.PutUint16(dst[pos+versionSize:pos+pduPrefixSize], uint16(pduLength))
	copy(dst[pos+pduPrefixSize:pos+pduPrefixSize+ldpIdentifierSize], pdu.LDPIdentifier[:])
	binary.BigEndian.PutUint16(dst[pos+pduPrefixSize+ldpIdentifierSize:pos+pduFixedHeaderSize], pdu.LabelSpaceID)
	pos += pduFixedHeaderSize

	for index, message := range pdu.Messages {
		next, err := writeMessageAt(dst, pos, message)
		if err != nil {
			return nil, err
		}
		if next-pos != messageSizes[index] {
			return nil, protocolError(ErrBadMessageLength, "encoding", pos,
				"internal message size mismatch")
		}
		pos = next
	}
	if pos != start+frameSize {
		return nil, protocolError(ErrBadPDULength, "encoding", pos,
			"internal PDU size mismatch")
	}
	return dst, nil
}

// EncodeMessage serializes one standalone LDP message.  A message normally
// appears inside a PDU; this helper is useful for tests and debug dumps.
func EncodeMessage(message *Message) ([]byte, error) {
	return AppendMessage(nil, message)
}

// AppendMessage appends one encoded message to dst.
func AppendMessage(dst []byte, message *Message) ([]byte, error) {
	if message == nil {
		return nil, errors.New("ldp: cannot encode nil message")
	}
	parameterLength, lengthValue, err := messageLengths(message)
	if err != nil {
		return nil, err
	}
	dst = appendUint16(dst, messageTypeFlags(message))
	dst = appendUint16(dst, uint16(lengthValue))
	dst = appendUint32(dst, message.MessageID)
	if message.Parameters != nil {
		dst = append(dst, message.Parameters...)
	} else {
		for _, tlv := range message.TLVs {
			dst, err = AppendTLV(dst, tlv)
			if err != nil {
				return nil, err
			}
		}
	}
	if encoded := messageHeaderSize + lengthValue; encoded != messageWireSize(parameterLength) {
		return nil, protocolError(ErrBadMessageLength, "encoding", 0,
			"internal message length mismatch")
	}
	return dst, nil
}

// EncodeTLV serializes one TLV.
func EncodeTLV(tlv TLV) ([]byte, error) {
	return AppendTLV(nil, tlv)
}

// AppendTLV appends one encoded TLV to dst.
func AppendTLV(dst []byte, tlv TLV) ([]byte, error) {
	if len(tlv.Value) > maxUint16 {
		return nil, fmt.Errorf("%w: TLV value length %d exceeds %d",
			ErrEncodedLengthOverflow, len(tlv.Value), maxUint16)
	}
	dst = appendUint16(dst, tlvTypeFlags(tlv))
	dst = appendUint16(dst, uint16(len(tlv.Value)))
	dst = append(dst, tlv.Value...)
	return dst, nil
}

// MessageEncodedSize returns the complete wire size of a message and validates
// its length fields.
func MessageEncodedSize(message *Message) (int, error) {
	if message == nil {
		return 0, errors.New("ldp: cannot size nil message")
	}
	_, lengthValue, err := messageLengths(message)
	if err != nil {
		return 0, err
	}
	return messageHeaderSize + lengthValue, nil
}

func messageLengths(message *Message) (parameterLength int, lengthValue int, err error) {
	if message.Parameters != nil {
		parameterLength = len(message.Parameters)
	} else {
		for _, tlv := range message.TLVs {
			if len(tlv.Value) > maxUint16 {
				return 0, 0, fmt.Errorf("%w: TLV value length %d exceeds %d",
					ErrEncodedLengthOverflow, len(tlv.Value), maxUint16)
			}
			parameterLength += tlvHeaderSize + len(tlv.Value)
		}
	}
	lengthValue = messageIDSize + parameterLength
	if lengthValue > maxUint16 {
		return 0, 0, fmt.Errorf("%w: Message Length value %d exceeds %d",
			ErrEncodedLengthOverflow, lengthValue, maxUint16)
	}
	return parameterLength, lengthValue, nil
}

func messageWireSize(parameterLength int) int {
	return messageHeaderSize + messageIDSize + parameterLength
}

func writeMessageAt(dst []byte, position int, message *Message) (int, error) {
	parameterLength, lengthValue, err := messageLengths(message)
	if err != nil {
		return position, err
	}
	binary.BigEndian.PutUint16(dst[position:position+2], messageTypeFlags(message))
	binary.BigEndian.PutUint16(dst[position+2:position+4], uint16(lengthValue))
	binary.BigEndian.PutUint32(dst[position+4:position+8], message.MessageID)
	position += messageHeaderSize + messageIDSize
	if message.Parameters != nil {
		copy(dst[position:position+parameterLength], message.Parameters)
		position += parameterLength
		return position, nil
	}
	for _, tlv := range message.TLVs {
		next, err := writeTLVAt(dst, position, tlv)
		if err != nil {
			return position, err
		}
		position = next
	}
	return position, nil
}

func writeTLVAt(dst []byte, position int, tlv TLV) (int, error) {
	if len(tlv.Value) > maxUint16 {
		return position, fmt.Errorf("%w: TLV value length %d exceeds %d",
			ErrEncodedLengthOverflow, len(tlv.Value), maxUint16)
	}
	binary.BigEndian.PutUint16(dst[position:position+2], tlvTypeFlags(tlv))
	binary.BigEndian.PutUint16(dst[position+2:position+4], uint16(len(tlv.Value)))
	copy(dst[position+tlvHeaderSize:position+tlvHeaderSize+len(tlv.Value)], tlv.Value)
	return position + tlvHeaderSize + len(tlv.Value), nil
}

func messageTypeFlags(message *Message) uint16 {
	flags := message.Type & MessageTypeMask
	if message.Unknown {
		flags |= MessageUnknownFlag
	}
	return flags
}

func tlvTypeFlags(tlv TLV) uint16 {
	flags := tlv.Type & TLVTypeMask
	if tlv.Unknown {
		flags |= TLVUnknownFlag
	}
	if tlv.Forward {
		flags |= TLVForwardFlag
	}
	return flags
}

func appendUint16(dst []byte, value uint16) []byte {
	var encoded [2]byte
	binary.BigEndian.PutUint16(encoded[:], value)
	return append(dst, encoded[:]...)
}

func appendUint32(dst []byte, value uint32) []byte {
	var encoded [4]byte
	binary.BigEndian.PutUint32(encoded[:], value)
	return append(dst, encoded[:]...)
}

// Encoder writes encoded PDUs or messages to an io.Writer using a reusable
// internal buffer.  It is not safe for concurrent use; create one Encoder
// per writer/goroutine or use the package-level Encode functions.
type Encoder struct {
	writer io.Writer
	buffer []byte
}

// NewEncoder creates a streaming LDP encoder.
func NewEncoder(writer io.Writer) *Encoder {
	return &Encoder{writer: writer}
}

// WritePDU encodes and writes one PDU in a single Write call.
func (e *Encoder) WritePDU(pdu *PDU) error {
	encoded, err := AppendPDU(e.buffer[:0], pdu)
	if err != nil {
		return err
	}
	e.buffer = encoded
	_, err = e.writer.Write(encoded)
	return err
}

// WriteMessage encodes and writes one standalone message.
func (e *Encoder) WriteMessage(message *Message) error {
	encoded, err := AppendMessage(e.buffer[:0], message)
	if err != nil {
		return err
	}
	e.buffer = encoded
	_, err = e.writer.Write(encoded)
	return err
}

// WriteTLV encodes and writes one TLV.
func (e *Encoder) WriteTLV(tlv TLV) error {
	encoded, err := AppendTLV(e.buffer[:0], tlv)
	if err != nil {
		return err
	}
	e.buffer = encoded
	_, err = e.writer.Write(encoded)
	return err
}
