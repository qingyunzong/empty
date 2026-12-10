package bmp

import (
	"encoding/binary"
	"fmt"
)

// BGPHeaderSize is the fixed BGP message header size: 16-byte marker,
// two-byte length, and one-byte type.
const BGPHeaderSize = 19

// ParseMessage decodes exactly one complete BMP frame from data.
// It returns ErrTrailingBytes when data contains bytes after the frame.
func ParseMessage(data []byte) (*Message, error) {
	message, err := parseFrame(data, 0)
	if err != nil {
		return nil, err
	}
	if len(message.Raw) != len(data) {
		return nil, decodeError(ErrTrailingBytes, int64(len(message.Raw)), 0,
			fmt.Sprintf("frame ends at %d but input has %d bytes", len(message.Raw), len(data)))
	}
	return message, nil
}

// ParseFirst decodes the first BMP frame in data and returns its consumed
// byte count. It is useful for incremental or multi-frame byte slices.
func ParseFirst(data []byte) (*Message, int, error) {
	message, err := parseFrame(data, 0)
	if err != nil {
		return nil, 0, err
	}
	return message, len(message.Raw), nil
}

func parseFrame(data []byte, base int64) (*Message, error) {
	if len(data) < CommonHeaderSize {
		return nil, decodeError(ErrShortCommonHeader, base+int64(len(data)), base,
			fmt.Sprintf("common header requires %d bytes, got %d", CommonHeaderSize, len(data)))
	}

	if data[0] != Version {
		return nil, frameDecodeError(ErrInvalidVersion, base,
			fmt.Sprintf("unsupported BMP version %d; expected %d", data[0], Version))
	}

	declaredLength := int(binary.BigEndian.Uint32(data[1:5]))
	messageType := MessageType(data[5])

	if declaredLength < CommonHeaderSize {
		return nil, decodeError(ErrInvalidMessageLength, base+1, base,
			fmt.Sprintf("message length %d is smaller than common header %d", declaredLength, CommonHeaderSize))
	}
	if declaredLength > len(data) {
		return nil, decodeError(ErrTruncatedFrame, base+int64(len(data)), base,
			fmt.Sprintf("declared length %d exceeds available bytes %d", declaredLength, len(data)))
	}
	if !knownMessageType(messageType) {
		return nil, decodeError(ErrInvalidMessageType, base+5, base,
			fmt.Sprintf("unknown BMP message type %d", messageType))
	}

	frame := data[:declaredLength]
	message := &Message{
		Offset: base,
		Type:   messageType,
		Raw:    frame,
	}
	body := frame[CommonHeaderSize:]

	switch messageType {
	case TypeRouteMonitoring:
		peer, err := parsePeerHeader(body, base, CommonHeaderSize)
		if err != nil {
			return nil, err
		}
		bgpPDU := body[PeerHeaderSize:]
		if len(bgpPDU) < BGPHeaderSize {
			return nil, decodeError(ErrTruncatedFrame, base+int64(CommonHeaderSize+PeerHeaderSize+len(bgpPDU)), base,
				fmt.Sprintf("route monitoring BGP PDU requires %d bytes, got %d", BGPHeaderSize, len(bgpPDU)))
		}
		message.PeerHeader = peer
		message.Body = &RouteMonitoring{BGP: bgpPDU}

	case TypeStatisticsReport:
		peer, err := parsePeerHeader(body, base, CommonHeaderSize)
		if err != nil {
			return nil, err
		}
		report, err := parseStatisticsReport(body[PeerHeaderSize:], base+int64(CommonHeaderSize+PeerHeaderSize))
		if err != nil {
			return nil, err
		}
		message.PeerHeader = peer
		message.Body = report

	case TypePeerDown:
		peer, err := parsePeerHeader(body, base, CommonHeaderSize)
		if err != nil {
			return nil, err
		}
		afterPeer := body[PeerHeaderSize:]
		if len(afterPeer) < 1 {
			return nil, decodeError(ErrPeerHeaderLength, base+int64(CommonHeaderSize+PeerHeaderSize), base,
				"peer down message is missing reason byte")
		}
		reason := afterPeer[0]
		dataPayload := afterPeer[1:]
		if reason == PeerDownLocalClosedWithNotification || reason == PeerDownRemoteClosedWithNotification {
			if len(dataPayload) < BGPHeaderSize {
				return nil, decodeError(ErrTruncatedFrame, base+int64(CommonHeaderSize+PeerHeaderSize+1+len(dataPayload)), base,
					fmt.Sprintf("peer down reason %d requires a BGP NOTIFICATION PDU of at least %d bytes", reason, BGPHeaderSize))
			}
		} else if reason == PeerDownLocalClosedNoNotification && len(dataPayload) < 2 {
			return nil, decodeError(ErrTruncatedFrame, base+int64(CommonHeaderSize+PeerHeaderSize+1+len(dataPayload)), base,
				"peer down reason 2 requires a two-byte FSM event code")
		}
		message.PeerHeader = peer
		message.Body = &PeerDown{Reason: reason, Data: dataPayload}

	case TypePeerUp:
		peer, err := parsePeerHeader(body, base, CommonHeaderSize)
		if err != nil {
			return nil, err
		}
		afterPeer := body[PeerHeaderSize:]
		if len(afterPeer) < PeerUpFixedSize {
			return nil, decodeError(ErrPeerHeaderLength, base+int64(CommonHeaderSize+PeerHeaderSize+len(afterPeer)), base,
				fmt.Sprintf("peer up fixed fields require %d bytes after peer header, got %d", PeerUpFixedSize, len(afterPeer)))
		}
		up := &PeerUp{
			LocalPort:  binary.BigEndian.Uint16(afterPeer[16:18]),
			RemotePort: binary.BigEndian.Uint16(afterPeer[18:20]),
		}
		copy(up.LocalAddress[:], afterPeer[0:16])
		tlvs, err := parseTLVs(afterPeer[PeerUpFixedSize:], base, CommonHeaderSize+PeerHeaderSize+PeerUpFixedSize)
		if err != nil {
			return nil, err
		}
		up.Information = tlvs
		message.PeerHeader = peer
		message.Body = up

	case TypeInitiation:
		tlvs, err := parseTLVs(body, base, CommonHeaderSize)
		if err != nil {
			return nil, err
		}
		message.Body = &Initiation{Information: tlvs}

	case TypeTermination:
		tlvs, err := parseTLVs(body, base, CommonHeaderSize)
		if err != nil {
			return nil, err
		}
		message.Body = &Termination{Information: tlvs}

	case TypeRouteMirroring:
		peer, err := parsePeerHeader(body, base, CommonHeaderSize)
		if err != nil {
			return nil, err
		}
		tlvs, err := parseTLVs(body[PeerHeaderSize:], base, CommonHeaderSize+PeerHeaderSize)
		if err != nil {
			return nil, err
		}
		message.PeerHeader = peer
		message.Body = &RouteMirroring{TLVs: tlvs}
	}

	return message, nil
}

func knownMessageType(messageType MessageType) bool {
	switch messageType {
	case TypeRouteMonitoring, TypeStatisticsReport, TypePeerDown, TypePeerUp,
		TypeInitiation, TypeTermination, TypeRouteMirroring:
		return true
	default:
		return false
	}
}

func parsePeerHeader(body []byte, base int64, bodyOffset int) (*PeerHeader, error) {
	if len(body) < PeerHeaderSize {
		return nil, decodeError(ErrPeerHeaderTruncated, base+int64(bodyOffset+len(body)), base,
			fmt.Sprintf("per-peer header requires %d bytes, got %d", PeerHeaderSize, len(body)))
	}

	peer := &PeerHeader{
		Type:                  body[0],
		Flags:                 body[1],
		AS:                    binary.BigEndian.Uint32(body[26:30]),
		TimestampSeconds:      binary.BigEndian.Uint32(body[34:38]),
		TimestampMicroseconds: binary.BigEndian.Uint32(body[38:42]),
	}
	copy(peer.Distinguisher[:], body[2:10])
	copy(peer.Address[:], body[10:26])
	copy(peer.BGPID[:], body[30:34])
	return peer, nil
}

// parseTLVs parses a sequence of two-byte type, two-byte length, value items.
// bufOffset is the position of buf[0] relative to the containing frame.
func parseTLVs(buf []byte, base int64, bufOffset int) ([]TLV, error) {
	tlvs := make([]TLV, 0)
	pos := 0
	for pos < len(buf) {
		if len(buf)-pos < 4 {
			return nil, decodeError(ErrTLVHeaderTruncated, base+int64(bufOffset+pos), base,
				fmt.Sprintf("TLV header at item %d requires 4 bytes, %d remain", len(tlvs), len(buf)-pos))
		}

		itemType := binary.BigEndian.Uint16(buf[pos : pos+2])
		valueLength := int(binary.BigEndian.Uint16(buf[pos+2 : pos+4]))
		valueStart := pos + 4
		valueEnd := valueStart + valueLength
		if valueEnd > len(buf) {
			return nil, decodeError(ErrTLVLengthOutOfBounds, base+int64(bufOffset+pos+2), base,
				fmt.Sprintf("TLV type %d length %d exceeds remaining %d bytes", itemType, valueLength, len(buf)-valueStart))
		}

		tlvs = append(tlvs, TLV{Type: itemType, Value: buf[valueStart:valueEnd]})
		pos = valueEnd
	}
	return tlvs, nil
}

func parseStatisticsReport(buf []byte, offset int64) (*StatisticsReport, error) {
	if len(buf) < 2 {
		return nil, decodeError(ErrStatisticsCountOutOfBounds, offset, offset-CommonHeaderSize-PeerHeaderSize,
			"statistics report is missing count field")
	}

	count := binary.BigEndian.Uint16(buf[0:2])
	report := &StatisticsReport{Count: count, Statistics: make([]Statistic, 0, count)}
	pos := 2
	for index := 0; index < int(count); index++ {
		if len(buf)-pos < 4 {
			return nil, decodeError(ErrStatisticsCountOutOfBounds, offset+int64(pos), offset-CommonHeaderSize-PeerHeaderSize,
				fmt.Sprintf("statistics item %d header is truncated: %d bytes remain", index, len(buf)-pos))
		}

		statType := binary.BigEndian.Uint16(buf[pos : pos+2])
		valueLength := int(binary.BigEndian.Uint16(buf[pos+2 : pos+4]))
		valueStart := pos + 4
		valueEnd := valueStart + valueLength
		if valueEnd > len(buf) {
			return nil, decodeError(ErrStatisticsLengthOutOfBounds, offset+int64(pos+2), offset-CommonHeaderSize-PeerHeaderSize,
				fmt.Sprintf("statistics item %d type %d length %d exceeds remaining %d bytes",
					index, statType, valueLength, len(buf)-valueStart))
		}

		report.Statistics = append(report.Statistics, Statistic{
			Type:  statType,
			Value: buf[valueStart:valueEnd],
		})
		pos = valueEnd
	}

	if pos != len(buf) {
		return nil, decodeError(ErrStatisticsCountOutOfBounds, offset+int64(pos), offset-CommonHeaderSize-PeerHeaderSize,
			fmt.Sprintf("statistics count %d consumes %d bytes but payload has %d", count, pos, len(buf)))
	}
	return report, nil
}
