package bmp

import (
	"encoding/binary"
	"fmt"
	"math"
)

// Encode serializes one BMP message. The returned byte slice is independent
// of the message structures and can be written to a BMP connection.
func Encode(message *Message) ([]byte, error) {
	return AppendMessage(nil, message)
}

// EncodeMessage is an alias for Encode.
func EncodeMessage(message *Message) ([]byte, error) {
	return Encode(message)
}

// AppendMessage appends the encoded BMP frame to dst and returns the result.
func AppendMessage(dst []byte, message *Message) ([]byte, error) {
	payload, err := encodeMessagePayload(message)
	if err != nil {
		return dst, err
	}
	if len(payload) > math.MaxUint32-CommonHeaderSize {
		return dst, decodeError(ErrInvalidEncode, 0, 0, "encoded BMP message is too large")
	}

	frameStart := len(dst)
	dst = append(dst, 0, 0, 0, 0, 0, 0)
	dst = append(dst, payload...)
	totalLength := len(dst) - frameStart
	dst[frameStart] = Version
	binary.BigEndian.PutUint32(dst[frameStart+1:frameStart+5], uint32(totalLength))
	dst[frameStart+5] = byte(message.Type)
	return dst, nil
}

func encodeMessagePayload(message *Message) ([]byte, error) {
	if message == nil {
		return nil, decodeError(ErrNilMessage, 0, 0, "cannot encode nil BMP message")
	}

	switch message.Type {
	case TypeRouteMonitoring:
		body, ok := message.Body.(*RouteMonitoring)
		if !ok || body == nil {
			return nil, typeMismatchError(message.Type, message.Body)
		}
		peerBytes, err := encodePeerHeader(message.PeerHeader)
		if err != nil {
			return nil, err
		}
		return append(peerBytes, body.BGP...), nil

	case TypeStatisticsReport:
		body, ok := message.Body.(*StatisticsReport)
		if !ok || body == nil {
			return nil, typeMismatchError(message.Type, message.Body)
		}
		peerBytes, err := encodePeerHeader(message.PeerHeader)
		if err != nil {
			return nil, err
		}
		statsBytes, err := encodeStatisticsReport(body)
		if err != nil {
			return nil, err
		}
		return append(peerBytes, statsBytes...), nil

	case TypePeerDown:
		body, ok := message.Body.(*PeerDown)
		if !ok || body == nil {
			return nil, typeMismatchError(message.Type, message.Body)
		}
		peerBytes, err := encodePeerHeader(message.PeerHeader)
		if err != nil {
			return nil, err
		}
		payload := append(peerBytes, body.Reason)
		return append(payload, body.Data...), nil

	case TypePeerUp:
		body, ok := message.Body.(*PeerUp)
		if !ok || body == nil {
			return nil, typeMismatchError(message.Type, message.Body)
		}
		peerBytes, err := encodePeerHeader(message.PeerHeader)
		if err != nil {
			return nil, err
		}
		fixed := make([]byte, PeerUpFixedSize)
		copy(fixed[0:16], body.LocalAddress[:])
		binary.BigEndian.PutUint16(fixed[16:18], body.LocalPort)
		binary.BigEndian.PutUint16(fixed[18:20], body.RemotePort)
		payload := append(peerBytes, fixed...)
		return appendTLVs(payload, body.Information)

	case TypeInitiation:
		body, ok := message.Body.(*Initiation)
		if !ok || body == nil {
			return nil, typeMismatchError(message.Type, message.Body)
		}
		return appendTLVs(nil, body.Information)

	case TypeTermination:
		body, ok := message.Body.(*Termination)
		if !ok || body == nil {
			return nil, typeMismatchError(message.Type, message.Body)
		}
		return appendTLVs(nil, body.Information)

	case TypeRouteMirroring:
		body, ok := message.Body.(*RouteMirroring)
		if !ok || body == nil {
			return nil, typeMismatchError(message.Type, message.Body)
		}
		peerBytes, err := encodePeerHeader(message.PeerHeader)
		if err != nil {
			return nil, err
		}
		return appendTLVs(peerBytes, body.TLVs)

	default:
		return nil, decodeError(ErrInvalidMessageType, 5, 0,
			"cannot encode unknown BMP message type")
	}
}

func encodePeerHeader(peer *PeerHeader) ([]byte, error) {
	if peer == nil {
		return nil, decodeError(ErrInvalidEncode, CommonHeaderSize, 0,
			"peer-bearing BMP message requires a non-nil PeerHeader")
	}
	out := make([]byte, PeerHeaderSize)
	out[0] = peer.Type
	out[1] = peer.Flags
	copy(out[2:10], peer.Distinguisher[:])
	copy(out[10:26], peer.Address[:])
	binary.BigEndian.PutUint32(out[26:30], peer.AS)
	copy(out[30:34], peer.BGPID[:])
	binary.BigEndian.PutUint32(out[34:38], peer.TimestampSeconds)
	binary.BigEndian.PutUint32(out[38:42], peer.TimestampMicroseconds)
	return out, nil
}

func encodeStatisticsReport(report *StatisticsReport) ([]byte, error) {
	if len(report.Statistics) > math.MaxUint16 {
		return nil, decodeError(ErrInvalidEncode, CommonHeaderSize+PeerHeaderSize, 0,
			"statistics count exceeds uint16 range")
	}
	if int(report.Count) != len(report.Statistics) {
		return nil, decodeError(ErrStatisticsCountOutOfBounds, CommonHeaderSize+PeerHeaderSize, 0,
			"statistics Count does not match number of Statistics items")
	}

	out := make([]byte, 2)
	binary.BigEndian.PutUint16(out[0:2], report.Count)
	for _, item := range report.Statistics {
		if len(item.Value) > math.MaxUint16 {
			return nil, decodeError(ErrStatisticsLengthOutOfBounds, 0, 0,
				"statistics value length exceeds uint16 range")
		}
		out = binary.BigEndian.AppendUint16(out, item.Type)
		out = binary.BigEndian.AppendUint16(out, uint16(len(item.Value)))
		out = append(out, item.Value...)
	}
	return out, nil
}

func appendTLVs(dst []byte, items []TLV) ([]byte, error) {
	for _, item := range items {
		if len(item.Value) > math.MaxUint16 {
			return nil, decodeError(ErrTLVLengthOutOfBounds, 0, 0,
				fmt.Sprintf("TLV type %d value length %d exceeds uint16", item.Type, len(item.Value)))
		}
		dst = binary.BigEndian.AppendUint16(dst, item.Type)
		dst = binary.BigEndian.AppendUint16(dst, uint16(len(item.Value)))
		dst = append(dst, item.Value...)
	}
	return dst, nil
}

func typeMismatchError(messageType MessageType, body MessageBody) error {
	return decodeError(ErrInvalidEncode, 0, 0,
		"message type "+messageType.String()+" has incompatible body "+bodyTypeName(body))
}

func bodyTypeName(body MessageBody) string {
	if body == nil {
		return "<nil>"
	}
	return fmt.Sprintf("%T", body)
}
