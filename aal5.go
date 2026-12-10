package framecodec

import (
	"encoding/binary"
	"fmt"
	"hash/crc32"
)

// AAL5Trailer is the final eight-octet AAL5 CPCS-PDU trailer before CRC removal.
// Length counts payload bytes only and excludes padding and the trailer.
type AAL5Trailer struct {
	CPCSUU              byte
	CommonPartIndicator byte
	Length              uint16
	CRC32               uint32
}

// AAL5PDU is a decoded AAL5 CPCS-PDU.
type AAL5PDU struct {
	Payload []byte
	Padding []byte
	Trailer AAL5Trailer
}

// AAL5Options controls optional validation.
type AAL5Options struct {
	SkipCRC bool
}

// DecodeAAL5 decodes and validates one complete AAL5 CPCS-PDU, including the
// trailer CRC-32. The input must be a positive multiple of 48 octets.
func DecodeAAL5(pdu []byte) (AAL5PDU, error) {
	return DecodeAAL5WithOptions(pdu, AAL5Options{})
}

// DecodeAAL5WithOptions decodes one complete AAL5 CPCS-PDU with explicit
// validation options. Length is checked before any payload slice is formed.
func DecodeAAL5WithOptions(pdu []byte, options AAL5Options) (AAL5PDU, error) {
	if len(pdu) > MaxPacketSize {
		return AAL5PDU{}, fmt.Errorf("%w: got %d octets", ErrPacketTooLarge, len(pdu))
	}
	if len(pdu) == 0 || len(pdu)%48 != 0 {
		return AAL5PDU{}, fmt.Errorf("%w: got %d octets", ErrAAL5Alignment, len(pdu))
	}

	trailerOffset := len(pdu) - 8
	trailer := AAL5Trailer{
		CPCSUU:              pdu[trailerOffset],
		CommonPartIndicator: pdu[trailerOffset+1],
		Length:              binary.BigEndian.Uint16(pdu[trailerOffset+2 : trailerOffset+4]),
		CRC32:               binary.BigEndian.Uint32(pdu[trailerOffset+4 : trailerOffset+8]),
	}

	payloadLength := int(trailer.Length)
	if payloadLength > trailerOffset {
		return AAL5PDU{}, fmt.Errorf("%w: length=%d body=%d", ErrAAL5Length, payloadLength, trailerOffset)
	}
	paddingLength := trailerOffset - payloadLength
	if paddingLength > 47 {
		return AAL5PDU{}, fmt.Errorf("%w: got %d", ErrAAL5Padding, paddingLength)
	}

	if !options.SkipCRC {
		computed := crc32.ChecksumIEEE(pdu[:len(pdu)-4])
		if computed != trailer.CRC32 {
			return AAL5PDU{}, fmt.Errorf("%w: got 0x%08x want 0x%08x", ErrAAL5CRC, trailer.CRC32, computed)
		}
	}

	return AAL5PDU{
		Payload: pdu[:payloadLength],
		Padding: pdu[payloadLength:trailerOffset],
		Trailer: trailer,
	}, nil
}

// EncodeAAL5 builds a complete zero-padded AAL5 CPCS-PDU with a zero CPCS-UU,
// zero CPI, correct Length, and CRC-32.
func EncodeAAL5(payload []byte) ([]byte, error) {
	if len(payload) > 0xFFFF {
		return nil, fmt.Errorf("%w: got %d", ErrAAL5TooLong, len(payload))
	}

	totalLength := ((len(payload) + 8 + 47) / 48) * 48
	if totalLength > MaxPacketSize {
		return nil, fmt.Errorf("%w: encoded length %d", ErrPacketTooLarge, totalLength)
	}

	pdu := make([]byte, totalLength)
	copy(pdu, payload)
	trailerOffset := totalLength - 8
	binary.BigEndian.PutUint16(pdu[trailerOffset+2:trailerOffset+4], uint16(len(payload)))
	crc := crc32.ChecksumIEEE(pdu[:totalLength-4])
	binary.BigEndian.PutUint32(pdu[totalLength-4:], crc)
	return pdu, nil
}
