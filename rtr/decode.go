package rtr

import (
	"encoding/binary"
	"unicode/utf8"
)

// DecodeFrame decodes one complete PDU from the head of buf using
// DefaultMaxPDU as the per-PDU size bound. It returns the decoded PDU, the
// number of bytes consumed, and any error.
//
// ErrIncomplete (possibly wrapped) means buf does not yet hold a full
// frame; the returned consume count is zero in that case.
func DecodeFrame(buf []byte) (p PDU, consumed int, err error) {
	return DecodeFrameN(buf, DefaultMaxPDU)
}

// DecodeFrameN is DecodeFrame with an explicit per-PDU size bound. The
// bound caps the largest length field the parser is willing to trust.
func DecodeFrameN(buf []byte, maxPDU int) (PDU, int, error) {
	if len(buf) < 8 {
		return nil, 0, ErrIncomplete
	}
	version := buf[0]
	pduType := buf[1]
	length := int(binary.BigEndian.Uint32(buf[4:8]))
	if version != Version {
		return nil, 0, proto(ErrBadVersion, "")
	}
	if length < 8 {
		return nil, 0, proto(ErrBadLength, "common header")
	}
	if length > maxPDU {
		return nil, 0, proto(ErrPDUTooLarge, "")
	}
	if len(buf) < length {
		return nil, 0, ErrIncomplete
	}
	if err := validateCommonHeader(pduType, buf); err != nil {
		return nil, 0, err
	}

	p, err := decodePayload(pduType, buf, length)
	if err != nil {
		return nil, 0, err
	}
	return p, length, nil
}

// validateCommonHeader enforces the two reserved zero octets. Cache
// Response and End of Data reuse those octets for the Session ID.
func validateCommonHeader(pduType uint8, b []byte) error {
	if pduType == TypeCacheResponse || pduType == TypeEndOfData {
		return nil
	}
	if b[2] != 0 || b[3] != 0 {
		return proto(ErrReserved, "common header")
	}
	return nil
}

func decodePayload(pduType uint8, b []byte, length int) (PDU, error) {
	switch pduType {
	case TypeSerialQuery:
		if length != lenSerialQuery {
			return nil, proto(ErrBadLength, "Serial Query")
		}
		return &SerialQuery{Serial: binary.BigEndian.Uint32(b[8:12])}, nil

	case TypeResetQuery:
		if length != lenResetQuery {
			return nil, proto(ErrBadLength, "Reset Query")
		}
		return &ResetQuery{}, nil

	case TypeCacheResponse:
		if length != lenCacheResponse {
			return nil, proto(ErrBadLength, "Cache Response")
		}
		return &CacheResponse{SessionID: binary.BigEndian.Uint16(b[2:4])}, nil

	case TypeIPv4Prefix:
		if length != lenIPv4Prefix {
			return nil, proto(ErrBadLength, "IPv4 Prefix")
		}
		if b[11] != 0 {
			return nil, proto(ErrReserved, "IPv4 Prefix")
		}
		flags, prefixLen, maxLen := b[8], b[9], b[10]
		if flags&^FlagAnnounce != 0 {
			return nil, proto(ErrBadFlags, "IPv4 Prefix")
		}
		if prefixLen > 32 || maxLen > 32 || maxLen < prefixLen {
			return nil, proto(ErrBadPrefix, "IPv4 Prefix")
		}
		p := &IPv4Prefix{
			Flags:            flags,
			PrefixLen:        prefixLen,
			MaxLen:           maxLen,
			AutonomousSystem: binary.BigEndian.Uint32(b[16:20]),
		}
		copy(p.Prefix[:], b[12:16])
		return p, nil

	case TypeIPv6Prefix:
		if length != lenIPv6Prefix {
			return nil, proto(ErrBadLength, "IPv6 Prefix")
		}
		if b[11] != 0 {
			return nil, proto(ErrReserved, "IPv6 Prefix")
		}
		flags, prefixLen, maxLen := b[8], b[9], b[10]
		if flags&^FlagAnnounce != 0 {
			return nil, proto(ErrBadFlags, "IPv6 Prefix")
		}
		if prefixLen > 128 || maxLen > 128 || maxLen < prefixLen {
			return nil, proto(ErrBadPrefix, "IPv6 Prefix")
		}
		p := &IPv6Prefix{
			Flags:            flags,
			PrefixLen:        prefixLen,
			MaxLen:           maxLen,
			AutonomousSystem: binary.BigEndian.Uint32(b[28:32]),
		}
		copy(p.Prefix[:], b[12:28])
		return p, nil

	case TypeEndOfData:
		if length != lenEndOfData {
			return nil, proto(ErrBadLength, "End of Data")
		}
		return &EndOfData{
			SessionID: binary.BigEndian.Uint16(b[2:4]),
			Serial:    binary.BigEndian.Uint32(b[8:12]),
			Interval:  binary.BigEndian.Uint32(b[12:16]),
			Retry:     binary.BigEndian.Uint32(b[16:20]),
			Expire:    binary.BigEndian.Uint32(b[20:24]),
		}, nil

	case TypeCacheReset:
		if length != lenCacheReset {
			return nil, proto(ErrBadLength, "Cache Reset")
		}
		return &CacheReset{}, nil

	case TypeRouterKey:
		return nil, proto(ErrUnsupportedType, "Router Key")

	case TypeErrorReport:
		return decodeErrorReport(b, length)

	default:
		return nil, proto(ErrUnknownType, "")
	}
}

func decodeErrorReport(b []byte, length int) (PDU, error) {
	if length < lenErrorReportMin {
		return nil, proto(ErrBadLength, "Error Report")
	}
	code := binary.BigEndian.Uint32(b[8:12])
	nestedLen := int64(binary.BigEndian.Uint32(b[12:16]))

	// Nested PDU occupies [16, 16+nestedLen); text length word follows.
	textLenOff := int64(16) + nestedLen
	if textLenOff+4 > int64(length) {
		return nil, proto(ErrOverflow, "nested PDU length")
	}
	textLen := int64(binary.BigEndian.Uint32(b[textLenOff : textLenOff+4]))
	textOff := textLenOff + 4
	if textOff+textLen != int64(length) {
		return nil, proto(ErrBadLength, "Error Report text length")
	}

	var nested []byte
	if nestedLen > 0 {
		nested = make([]byte, nestedLen)
		copy(nested, b[16:textLenOff])
	}
	textStart := int(textOff)
	text := b[textStart:length]
	if !utf8.Valid(text) {
		return nil, proto(ErrBadText, "decode")
	}
	var textCopy []byte
	if len(text) > 0 {
		textCopy = make([]byte, len(text))
		copy(textCopy, text)
	}

	return &ErrorReport{
		ErrorCode:    code,
		ErroneousPDU: nested,
		ErrorText:    textCopy,
	}, nil
}
