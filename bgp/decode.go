package bgp

import (
	"bytes"
	"encoding/binary"
)

// DecodeMessage decodes one complete BGP PDU.  The supplied slice may contain
// exactly the frame or a longer buffer; the BGP Length field selects the
// first declared PDU.  Returned fields are zero-copy views into data.
//
// Recoverable RFC 7606 faults can return both a partial Message and a
// *BGPError whose Action tells the caller whether to withdraw routes or
// reset the session.  Fatal framing/OPEN errors return a nil Message.
func DecodeMessage(data []byte, options ...Option) (*Message, error) {
	return decodeMessage(data, applyOptions(options))
}

// Decode is a concise alias for DecodeMessage.
func Decode(data []byte, options ...Option) (*Message, error) {
	return DecodeMessage(data, options...)
}

func decodeMessage(data []byte, opts DecodeOptions) (*Message, error) {
	if len(data) < HeaderSize {
		return nil, headerError(HeaderSubcodeBadMessageLength, "BGP header is shorter than 19 octets")
	}
	if !bytes.Equal(data[:MarkerSize], bgpMarker[:]) {
		return nil, headerError(HeaderSubcodeConnectionNotSynchronized, "BGP marker is not all ones")
	}

	declaredLength := int(binary.BigEndian.Uint16(data[16:18]))
	messageType := data[18]
	if declaredLength < HeaderSize {
		return nil, headerError(HeaderSubcodeBadMessageLength, "BGP Length is below 19")
	}
	if declaredLength > MaxMessageSize {
		return nil, headerError(HeaderSubcodeBadMessageLength, "BGP Length exceeds RFC 4271 maximum of 4096")
	}
	if declaredLength > len(data) {
		return nil, headerError(HeaderSubcodeBadMessageLength, "BGP Length exceeds available input")
	}
	frame := data[:declaredLength]

	switch messageType {
	case TypeOpen:
		if declaredLength < MinOpenLength {
			return nil, headerError(HeaderSubcodeBadMessageLength, "OPEN is shorter than 29 octets")
		}
		open, openErr := decodeOpen(frame)
		message := &Message{Type: messageType, Length: uint16(declaredLength), Raw: frame, Open: open}
		if openErr != nil {
			return message, openErr
		}
		return message, nil

	case TypeUpdate:
		if declaredLength < MinUpdateLength {
			return nil, headerError(HeaderSubcodeBadMessageLength, "UPDATE is shorter than 23 octets")
		}
		update, updateErr := decodeUpdate(frame, opts)
		message := &Message{Type: messageType, Length: uint16(declaredLength), Raw: frame, Update: update}
		if updateErr != nil {
			return message, updateErr
		}
		return message, nil

	case TypeNotification:
		if declaredLength < MinNotificationLen {
			return nil, headerError(HeaderSubcodeBadMessageLength, "NOTIFICATION is shorter than 21 octets")
		}
		return &Message{
			Type:         messageType,
			Length:       uint16(declaredLength),
			Raw:          frame,
			Notification: decodeNotification(frame),
		}, nil

	case TypeKeepalive:
		if declaredLength != HeaderSize {
			return nil, headerError(HeaderSubcodeBadMessageLength, "KEEPALIVE Length must be exactly 19")
		}
		return &Message{Type: messageType, Length: HeaderSize, Raw: frame}, nil

	default:
		return nil, headerError(HeaderSubcodeBadMessageType, "unknown BGP message type")
	}
}

// EncodeNotification builds a ready-to-send NOTIFICATION PDU.
func EncodeNotification(code, subcode uint8, data []byte) ([]byte, error) {
	return (&Message{Type: TypeNotification, Notification: &NotificationMessage{
		Code:    code,
		Subcode: subcode,
		Data:    data,
	}}).Encode()
}
