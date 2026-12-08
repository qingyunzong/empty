package snmpv3

import (
	"math"
)

// BER tag bytes used by SNMPv3 and SMIv2.
const (
	tagInteger        = 0x02
	tagOctetString    = 0x04
	tagNull           = 0x05
	tagOID            = 0x06
	tagSequence       = 0x30
	tagIPAddress      = 0x40
	tagCounter32      = 0x41
	tagGauge32        = 0x42
	tagTimeTicks      = 0x43
	tagOpaque         = 0x44
	tagCounter64      = 0x46
	tagNoSuchObject   = 0x80
	tagNoSuchInstance = 0x81
	tagEndOfMibView   = 0x82
)

// PDU context-specific constructed tags from RFC 3416.
const (
	pduGetRequest     = 0xA0
	pduGetNextRequest = 0xA1
	pduResponse       = 0xA2
	pduSetRequest     = 0xA3
	pduGetBulkRequest = 0xA5
	pduInformRequest  = 0xA6
	pduTrapV2         = 0xA7
	pduReport         = 0xA8
)

const (
	maxInt32 = int64(2147483647)
	minInt32 = int64(-2147483648)
)

type tlv struct {
	tag     byte
	content []byte
	next    int
}

// readTLV reads one complete, definite-length TLV. Its content slice aliases buf.
// The parser never follows nested TLVs, so attacker-controlled nesting cannot
// consume Go call stack through this helper.
func readTLV(buf []byte, pos int) (tlv, error) {
	if pos < 0 || pos >= len(buf) {
		return tlv{}, ErrTruncated
	}

	tag := buf[pos]
	if tag&0x1F == 0x1F {
		return tlv{}, fmtErrorf("%w: multi-byte tag numbers are not supported", ErrInvalidTag)
	}

	length, lengthEnd, err := readLength(buf, pos+1)
	if err != nil {
		return tlv{}, err
	}
	if length < 0 || length > len(buf)-lengthEnd {
		return tlv{}, ErrLengthTooLarge
	}

	contentEnd := lengthEnd + length
	return tlv{
		tag:     tag,
		content: buf[lengthEnd:contentEnd],
		next:    contentEnd,
	}, nil
}

// readLength parses a BER length at pos and returns the length and the offset
// immediately after the length octets.
func readLength(buf []byte, pos int) (int, int, error) {
	if pos >= len(buf) {
		return 0, pos, ErrTruncated
	}

	first := buf[pos]
	if first < 0x80 {
		return int(first), pos + 1, nil
	}
	if first == 0x80 {
		return 0, pos + 1, ErrIndefiniteLength
	}

	octetCount := int(first & 0x7F)
	if octetCount == 0 {
		return 0, pos + 1, ErrIndefiniteLength
	}
	if octetCount > 8 {
		return 0, pos + 1, ErrLengthOverflow
	}

	start := pos + 1
	end := start + octetCount
	if end > len(buf) {
		return 0, pos, ErrTruncated
	}
	if buf[start] == 0 {
		return 0, end, ErrNonCanonicalLength
	}

	var length uint64
	for i := 0; i < octetCount; i++ {
		length = length<<8 | uint64(buf[start+i])
	}

	remaining := uint64(len(buf) - end)
	if length > remaining {
		return 0, end, ErrLengthTooLarge
	}
	if length > uint64(math.MaxInt) {
		return 0, end, ErrLengthOverflow
	}
	return int(length), end, nil
}

func readExpectedTLV(buf []byte, pos int, want byte) (tlv, error) {
	item, err := readTLV(buf, pos)
	if err != nil {
		return tlv{}, err
	}
	if item.tag != want {
		return tlv{}, tagMismatch(want, item.tag)
	}
	return item, nil
}

// decodeCanonicalInteger decodes a minimal BER two's-complement INTEGER and
// rejects redundant leading sign octets.
func decodeCanonicalInteger(content []byte) (int64, error) {
	if len(content) == 0 {
		return 0, ErrTruncated
	}
	if len(content) > 8 {
		return 0, ErrIntegerOverflow
	}
	if len(content) > 1 {
		if content[0] == 0x00 && content[1]&0x80 == 0 {
			return 0, ErrNonCanonicalInteger
		}
		if content[0] == 0xFF && content[1]&0x80 != 0 {
			return 0, ErrNonCanonicalInteger
		}
	}

	var unsigned uint64
	for _, octet := range content {
		unsigned = unsigned<<8 | uint64(octet)
	}

	if content[0]&0x80 != 0 && len(content) < 8 {
		unsigned |= ^uint64(0) << (8 * len(content))
	}
	return int64(unsigned), nil
}

func decodeBoundedInteger(content []byte, minimum, maximum int64) (int64, error) {
	value, err := decodeCanonicalInteger(content)
	if err != nil {
		return 0, err
	}
	if value < minimum || value > maximum {
		return 0, fmtErrorf("%w: %d not in [%d,%d]", ErrIntegerOutOfRange, value, minimum, maximum)
	}
	return value, nil
}

// decodeUnsignedApplication decodes an SMI application unsigned integer.
// It accepts both the formal BER INTEGER encoding (including a 0x00 sign pad
// for values with the high bit set) and the compact raw unsigned dialect
// commonly used by SNMP implementations. Redundant leading zero octets are
// rejected.
func decodeUnsignedApplication(content []byte, bits int) (uint64, error) {
	if len(content) == 0 {
		return 0, ErrTruncated
	}
	width := bits / 8

	if content[0] == 0x00 {
		if len(content) == 1 {
			return 0, nil
		}
		if content[1]&0x80 == 0 || len(content) > width+1 {
			return 0, ErrNonCanonicalInteger
		}
		return decodeBigEndianUint(content[1:]), nil
	}
	if len(content) > width {
		return 0, ErrIntegerOverflow
	}
	return decodeBigEndianUint(content), nil
}

func decodeBigEndianUint(content []byte) uint64 {
	var value uint64
	for _, octet := range content {
		value = value<<8 | uint64(octet)
	}
	return value
}

func appendLength(dst []byte, length int) []byte {
	if length < 0x80 {
		return append(dst, byte(length))
	}

	var encoded [8]byte
	position := len(encoded)
	value := uint64(length)
	for value > 0 {
		position--
		encoded[position] = byte(value & 0xFF)
		value >>= 8
	}

	count := len(encoded) - position
	dst = append(dst, byte(0x80|count))
	return append(dst, encoded[position:]...)
}

func encodeTLV(tag byte, content []byte) []byte {
	out := make([]byte, 0, len(content)+8)
	out = append(out, tag)
	out = appendLength(out, len(content))
	return append(out, content...)
}
