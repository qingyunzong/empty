package kerberos

import (
	"errors"
	"fmt"
	"math"
	"strconv"
	"time"
)

const (
	ClassUniversal       = 0
	ClassApplication     = 1
	ClassContextSpecific = 2
	ClassPrivate         = 3
)

const (
	TagBoolean         uint64 = 1
	TagInteger         uint64 = 2
	TagBitString       uint64 = 3
	TagOctetString     uint64 = 4
	TagNull            uint64 = 5
	TagSequence        uint64 = 16
	TagGeneralizedTime uint64 = 24
	TagGeneralString   uint64 = 27
)

const (
	ApplicationTicket        uint64 = 1
	ApplicationAuthenticator uint64 = 2
	ApplicationASREQ         uint64 = 10
	ApplicationAPREQ         uint64 = 14
)

var (
	ErrTruncated             = errors.New("kerberos: truncated DER value")
	ErrTrailingBytes         = errors.New("kerberos: trailing DER bytes")
	ErrInvalidTag            = errors.New("kerberos: invalid DER tag")
	ErrNonMinimalTag         = errors.New("kerberos: non-minimal DER tag encoding")
	ErrIndefiniteLength      = errors.New("kerberos: indefinite length is not DER")
	ErrNonMinimalLength      = errors.New("kerberos: non-minimal DER length")
	ErrLengthTooLarge        = errors.New("kerberos: DER length too large")
	ErrUnexpectedTag         = errors.New("kerberos: unexpected DER tag")
	ErrInvalidBoolean        = errors.New("kerberos: invalid DER boolean")
	ErrInvalidInteger        = errors.New("kerberos: invalid DER integer")
	ErrNonMinimalInteger     = errors.New("kerberos: non-minimal DER integer")
	ErrIntegerOutOfRange     = errors.New("kerberos: integer out of supported range")
	ErrInvalidBitString      = errors.New("kerberos: invalid DER bit string")
	ErrNonCanonicalBitString = errors.New("kerberos: non-canonical DER bit string padding")
	ErrInvalidTime           = errors.New("kerberos: invalid Kerberos GeneralizedTime")
	ErrInvalidString         = errors.New("kerberos: invalid KerberosString")
	ErrInvalidPrincipal      = errors.New("kerberos: invalid PrincipalName")
	ErrInvalidAuthorization  = errors.New("kerberos: invalid AuthorizationData")
	ErrUnsupportedVersion    = errors.New("kerberos: unsupported Kerberos version")
	ErrUnexpectedMessageType = errors.New("kerberos: unexpected Kerberos message type")
)

type DecodeError struct {
	Offset  int
	Field   string
	Message string
	Err     error
}

func (e *DecodeError) Error() string {
	if e.Field != "" {
		return fmt.Sprintf("kerberos: %s: %s", e.Field, e.Message)
	}
	return "kerberos: " + e.Message
}

func (e *DecodeError) Unwrap() error { return e.Err }

func decodeError(offset int, field string, err error) error {
	return &DecodeError{Offset: offset, Field: field, Message: err.Error(), Err: err}
}

type TLV struct {
	Class       int
	Tag         uint64
	Constructed bool
	Offset      int
	HeaderLen   int
	Length      int
	Content     []byte
	End         int
}

func ReadTLV(data []byte, offset int) (TLV, int, error) {
	if offset < 0 || offset >= len(data) {
		return TLV{}, offset, decodeError(offset, "", ErrTruncated)
	}

	start := offset
	first := data[offset]
	offset++

	tlv := TLV{
		Class:       int(first >> 6),
		Constructed: first&0x20 != 0,
		Tag:         uint64(first & 0x1f),
		Offset:      start,
	}

	if tlv.Tag == 0x1f {
		value, next, err := readHighTag(data, offset)
		if err != nil {
			return TLV{}, offset, err
		}
		tlv.Tag = value
		offset = next
	}

	length, contentStart, err := readLength(data, offset)
	if err != nil {
		return TLV{}, offset, err
	}
	if length > len(data)-contentStart {
		return TLV{}, contentStart, decodeError(contentStart, "", ErrTruncated)
	}

	tlv.Length = length
	tlv.HeaderLen = contentStart - start
	tlv.Content = data[contentStart : contentStart+length]
	tlv.End = contentStart + length
	return tlv, tlv.End, nil
}

func ReadOneTLV(data []byte) (TLV, error) {
	tlv, next, err := ReadTLV(data, 0)
	if err != nil {
		return TLV{}, err
	}
	if next != len(data) {
		return TLV{}, decodeError(next, "", fmt.Errorf("%w: %d unexpected byte(s)", ErrTrailingBytes, len(data)-next))
	}
	return tlv, nil
}

func readHighTag(data []byte, offset int) (uint64, int, error) {
	var value uint64
	groups := 0
	for {
		if offset >= len(data) {
			return 0, offset, decodeError(offset, "", ErrTruncated)
		}
		b := data[offset]
		offset++
		payload := uint64(b & 0x7f)
		if groups == 0 && payload == 0 && b&0x80 != 0 {
			return 0, offset, decodeError(offset, "", ErrNonMinimalTag)
		}
		if value > (math.MaxUint64-payload)>>7 {
			return 0, offset, decodeError(offset, "", ErrInvalidTag)
		}
		value = (value << 7) | payload
		groups++
		if b&0x80 == 0 {
			break
		}
		if groups > 10 {
			return 0, offset, decodeError(offset, "", ErrInvalidTag)
		}
	}
	if value < 0x1f {
		return 0, offset, decodeError(offset, "", ErrNonMinimalTag)
	}
	return value, offset, nil
}

func readLength(data []byte, offset int) (int, int, error) {
	if offset >= len(data) {
		return 0, offset, decodeError(offset, "", ErrTruncated)
	}
	first := data[offset]
	offset++

	if first&0x80 == 0 {
		return int(first), offset, nil
	}

	count := int(first & 0x7f)
	if count == 0 {
		return 0, offset, decodeError(offset, "", ErrIndefiniteLength)
	}
	if count > strconv.IntSize/8 {
		return 0, offset, decodeError(offset, "", ErrLengthTooLarge)
	}

	var value uint64
	for i := 0; i < count; i++ {
		if offset >= len(data) {
			return 0, offset, decodeError(offset, "", ErrTruncated)
		}
		b := data[offset]
		offset++
		value = (value << 8) | uint64(b)
		if value == 0 {
			return 0, offset, decodeError(offset, "", ErrNonMinimalLength)
		}
	}
	if value < 0x80 {
		return 0, offset, decodeError(offset, "", ErrNonMinimalLength)
	}
	if value > uint64(math.MaxInt) {
		return 0, offset, decodeError(offset, "", ErrLengthTooLarge)
	}
	return int(value), offset, nil
}

func expectUniversal(tlv TLV, tag uint64, constructed bool, field string) error {
	if tlv.Class != ClassUniversal || tlv.Tag != tag || tlv.Constructed != constructed {
		err := fmt.Errorf("expected universal tag %d (constructed=%v), got class=%d tag=%d constructed=%v: %w",
			tag, constructed, tlv.Class, tlv.Tag, tlv.Constructed, ErrUnexpectedTag)
		return decodeError(tlv.Offset, field, err)
	}
	return nil
}

func expectApplication(tlv TLV, number uint64, field string) error {
	if tlv.Class != ClassApplication || tlv.Tag != number || !tlv.Constructed {
		err := fmt.Errorf("expected application [%d] constructed, got class=%d tag=%d constructed=%v: %w",
			number, tlv.Class, tlv.Tag, tlv.Constructed, ErrUnexpectedTag)
		return decodeError(tlv.Offset, field, err)
	}
	return nil
}

func DecodeBoolean(content []byte) (bool, error) {
	if len(content) != 1 {
		return false, decodeError(0, "BOOLEAN", fmt.Errorf("%w: length %d", ErrInvalidBoolean, len(content)))
	}
	switch content[0] {
	case 0x00:
		return false, nil
	case 0xff:
		return true, nil
	default:
		return false, decodeError(0, "BOOLEAN", fmt.Errorf("%w: value 0x%02x", ErrInvalidBoolean, content[0]))
	}
}

func DecodeInteger(content []byte) (int64, error) {
	if len(content) == 0 {
		return 0, decodeError(0, "INTEGER", ErrInvalidInteger)
	}
	if len(content) > 1 {
		if content[0] == 0x00 && content[1]&0x80 == 0 {
			return 0, decodeError(0, "INTEGER", fmt.Errorf("%w: redundant leading zero", ErrNonMinimalInteger))
		}
		if content[0] == 0xff && content[1]&0x80 != 0 {
			return 0, decodeError(0, "INTEGER", fmt.Errorf("%w: redundant leading one", ErrNonMinimalInteger))
		}
	}
	if len(content) > 8 {
		return 0, decodeError(0, "INTEGER", fmt.Errorf("%w: %d octets", ErrIntegerOutOfRange, len(content)))
	}

	if content[0]&0x80 == 0 {
		var value int64
		for _, b := range content {
			value = (value << 8) | int64(b)
		}
		return value, nil
	}

	var value int64
	for _, b := range content {
		value = (value << 8) | int64(b)
	}
	shift := uint(64 - 8*len(content))
	return value << shift >> shift, nil
}

func DecodeInt32(content []byte) (int32, error) {
	value, err := DecodeInteger(content)
	if err != nil {
		return 0, err
	}
	if value < math.MinInt32 || value > math.MaxInt32 {
		return 0, decodeError(0, "INTEGER", fmt.Errorf("%w: %d is not int32", ErrIntegerOutOfRange, value))
	}
	return int32(value), nil
}

func DecodeUint32(content []byte) (uint32, error) {
	value, err := DecodeInteger(content)
	if err != nil {
		return 0, err
	}
	if value < 0 || value > math.MaxUint32 {
		return 0, decodeError(0, "INTEGER", fmt.Errorf("%w: %d is not uint32", ErrIntegerOutOfRange, value))
	}
	return uint32(value), nil
}

func DecodeBitString(content []byte) (BitString, error) {
	if len(content) == 0 {
		return BitString{}, decodeError(0, "BIT STRING", ErrInvalidBitString)
	}
	unused := int(content[0])
	if unused > 7 {
		return BitString{}, decodeError(0, "BIT STRING", fmt.Errorf("%w: unused-bit count %d", ErrInvalidBitString, unused))
	}
	data := content[1:]
	if unused > 0 && len(data) > 0 {
		mask := byte((1 << unused) - 1)
		if data[len(data)-1]&mask != 0 {
			return BitString{}, decodeError(0, "BIT STRING", ErrNonCanonicalBitString)
		}
	}
	return BitString{UnusedBits: unused, Data: data}, nil
}

func DecodeGeneralizedTime(content []byte) (time.Time, error) {
	field := "GeneralizedTime"
	if len(content) != 15 || content[14] != 'Z' {
		return time.Time{}, decodeError(0, field, fmt.Errorf("%w: expected YYYYMMDDHHMMSSZ, got %q", ErrInvalidTime, string(content)))
	}
	for i := 0; i < 14; i++ {
		if content[i] < '0' || content[i] > '9' {
			return time.Time{}, decodeError(0, field, fmt.Errorf("%w: non-digit at position %d", ErrInvalidTime, i))
		}
	}
	year := int(content[0]-'0')*1000 + int(content[1]-'0')*100 + int(content[2]-'0')*10 + int(content[3]-'0')
	month := int(content[4]-'0')*10 + int(content[5]-'0')
	day := int(content[6]-'0')*10 + int(content[7]-'0')
	hour := int(content[8]-'0')*10 + int(content[9]-'0')
	minute := int(content[10]-'0')*10 + int(content[11]-'0')
	second := int(content[12]-'0')*10 + int(content[13]-'0')

	if month < 1 || month > 12 || hour > 23 || minute > 59 || second > 59 {
		return time.Time{}, decodeError(0, field, fmt.Errorf("%w: out-of-range calendar field", ErrInvalidTime))
	}
	days := daysInMonth(year, time.Month(month))
	if day < 1 || day > days {
		return time.Time{}, decodeError(0, field, fmt.Errorf("%w: invalid date %04d-%02d-%02d", ErrInvalidTime, year, month, day))
	}
	return time.Date(year, time.Month(month), day, hour, minute, second, 0, time.UTC), nil
}

func daysInMonth(year int, month time.Month) int {
	switch month {
	case time.January, time.March, time.May, time.July, time.August, time.October, time.December:
		return 31
	case time.April, time.June, time.September, time.November:
		return 30
	case time.February:
		if year%400 == 0 || (year%4 == 0 && year%100 != 0) {
			return 29
		}
		return 28
	default:
		return 0
	}
}

func DecodeKerberosString(content []byte) (string, error) {
	for i, b := range content {
		if b > 0x7f {
			return "", decodeError(i, "KerberosString", fmt.Errorf("%w: non-IA5 octet 0x%02x", ErrInvalidString, b))
		}
	}
	return string(content), nil
}

func ValidateKerberosText(value string) error {
	if value == "" {
		return decodeError(0, "KerberosString", fmt.Errorf("%w: empty value", ErrInvalidPrincipal))
	}
	for i := 0; i < len(value); i++ {
		b := value[i]
		if b > 0x7f || b < 0x20 || b == 0x7f {
			return decodeError(i, "KerberosString", fmt.Errorf("%w: control or non-IA5 character 0x%02x", ErrInvalidString, b))
		}
	}
	return nil
}

func AppendTLV(dst []byte, tag byte, content []byte) []byte {
	dst = append(dst, tag)
	dst = AppendLength(dst, len(content))
	return append(dst, content...)
}

func AppendLength(dst []byte, length int) []byte {
	if length < 0 {
		panic("kerberos: negative DER length")
	}
	if length < 0x80 {
		return append(dst, byte(length))
	}
	var encoded [8]byte
	count := 0
	for value := length; value > 0; value >>= 8 {
		encoded[count] = byte(value & 0xff)
		count++
	}
	dst = append(dst, byte(0x80|count))
	for i := count - 1; i >= 0; i-- {
		dst = append(dst, encoded[i])
	}
	return dst
}

func AppendBoolean(dst []byte, value bool) []byte {
	if value {
		return AppendTLV(dst, byte(TagBoolean), []byte{0xff})
	}
	return AppendTLV(dst, byte(TagBoolean), []byte{0x00})
}

func AppendInteger(dst []byte, value int64) []byte {
	var content []byte
	if value == 0 {
		content = []byte{0x00}
	} else if value > 0 {
		var raw [8]byte
		u := uint64(value)
		for i := 7; i >= 0; i-- {
			raw[i] = byte(u & 0xff)
			u >>= 8
		}
		start := 0
		for start < 7 && raw[start] == 0 {
			start++
		}
		content = append(content, raw[start:]...)
		if content[0]&0x80 != 0 {
			content = append([]byte{0x00}, content...)
		}
	} else {
		var raw [8]byte
		u := uint64(value)
		for i := 7; i >= 0; i-- {
			raw[i] = byte(u & 0xff)
			u >>= 8
		}
		content = raw[:]
		for len(content) > 1 && content[0] == 0xff && content[1]&0x80 != 0 {
			content = content[1:]
		}
	}
	return AppendTLV(dst, byte(TagInteger), content)
}

func AppendOctetString(dst []byte, value []byte) []byte {
	return AppendTLV(dst, byte(TagOctetString), value)
}

func AppendGeneralString(dst []byte, value string) []byte {
	return AppendTLV(dst, byte(TagGeneralString), []byte(value))
}

func AppendGeneralizedTime(dst []byte, value time.Time) []byte {
	return AppendTLV(dst, byte(TagGeneralizedTime), []byte(value.UTC().Format("20060102150405Z")))
}

func AppendBitString(dst []byte, unusedBits int, data []byte) []byte {
	content := make([]byte, 0, len(data)+1)
	content = append(content, byte(unusedBits))
	content = append(content, data...)
	return AppendTLV(dst, byte(TagBitString), content)
}

func AppendContext(dst []byte, number uint64, content []byte) []byte {
	if number < 0x1f {
		return AppendTLV(dst, byte(ClassContextSpecific<<6|0x20|number), content)
	}
	var tagBytes [10]byte
	count := 0
	value := number
	tagBytes[count] = byte(value&0x7f) | 0x80
	count++
	value >>= 7
	for value > 0 {
		tagBytes[count] = byte(value&0x7f) | 0x80
		count++
		value >>= 7
	}
	tagBytes[count-1] &^= 0x80
	dst = append(dst, byte(ClassContextSpecific<<6|0x20|0x1f))
	for i := count - 1; i >= 0; i-- {
		dst = append(dst, tagBytes[i])
	}
	dst = AppendLength(dst, len(content))
	return append(dst, content...)
}

func AppendApplication(dst []byte, number uint64, content []byte) []byte {
	if number < 0x1f {
		return AppendTLV(dst, byte(ClassApplication<<6|0x20|number), content)
	}
	var tagBytes [10]byte
	count := 0
	value := number
	tagBytes[count] = byte(value&0x7f) | 0x80
	count++
	value >>= 7
	for value > 0 {
		tagBytes[count] = byte(value&0x7f) | 0x80
		count++
		value >>= 7
	}
	tagBytes[count-1] &^= 0x80
	dst = append(dst, byte(ClassApplication<<6|0x20|0x1f))
	for i := count - 1; i >= 0; i-- {
		dst = append(dst, tagBytes[i])
	}
	dst = AppendLength(dst, len(content))
	return append(dst, content...)
}

func AppendSequence(dst []byte, content []byte) []byte {
	return AppendTLV(dst, byte(ClassUniversal<<6|0x20|TagSequence), content)
}

type sequenceCursor struct {
	data []byte
	off  int
}

func (c *sequenceCursor) takeContext(number uint64, required bool, field string) (TLV, bool, error) {
	if c.off >= len(c.data) {
		if required {
			return TLV{}, false, decodeError(c.off, field, fmt.Errorf("%w: missing context [%d]", ErrUnexpectedTag, number))
		}
		return TLV{}, false, nil
	}
	tlv, _, err := ReadTLV(c.data, c.off)
	if err != nil {
		return TLV{}, false, err
	}
	if tlv.Class != ClassContextSpecific || tlv.Tag != number {
		if required {
			err := fmt.Errorf("expected context [%d], got class=%d tag=%d: %w",
				number, tlv.Class, tlv.Tag, ErrUnexpectedTag)
			return TLV{}, false, decodeError(tlv.Offset, field, err)
		}
		return TLV{}, false, nil
	}
	if !tlv.Constructed {
		err := fmt.Errorf("context [%d] must use explicit constructed encoding: %w", number, ErrUnexpectedTag)
		return TLV{}, false, decodeError(tlv.Offset, field, err)
	}
	c.off = tlv.End
	return tlv, true, nil
}

func (c *sequenceCursor) requireEnd(field string) error {
	if c.off == len(c.data) {
		return nil
	}
	tlv, _, err := ReadTLV(c.data, c.off)
	if err != nil {
		return decodeError(c.off, field, fmt.Errorf("%w: %v", ErrTrailingBytes, err))
	}
	err = fmt.Errorf("unexpected context/class tag %d/%d: %w", tlv.Class, tlv.Tag, ErrUnexpectedTag)
	return decodeError(tlv.Offset, field, err)
}

func contextInner(tlv TLV, tag uint64, constructed bool, field string) (TLV, error) {
	inner, err := ReadOneTLV(tlv.Content)
	if err != nil {
		return TLV{}, decodeError(tlv.Offset, field, err)
	}
	if err := expectUniversal(inner, tag, constructed, field); err != nil {
		return TLV{}, err
	}
	return inner, nil
}

func readContextInt(c *sequenceCursor, number uint64, required bool, field string) (int64, bool, error) {
	tlv, present, err := c.takeContext(number, required, field)
	if err != nil || !present {
		return 0, false, err
	}
	inner, err := contextInner(tlv, TagInteger, false, field)
	if err != nil {
		return 0, true, err
	}
	value, err := DecodeInteger(inner.Content)
	if err != nil {
		return 0, true, decodeError(inner.Offset, field, err)
	}
	return value, true, nil
}

func readContextString(c *sequenceCursor, number uint64, required bool, field string) (string, bool, error) {
	tlv, present, err := c.takeContext(number, required, field)
	if err != nil || !present {
		return "", false, err
	}
	inner, err := contextInner(tlv, TagGeneralString, false, field)
	if err != nil {
		return "", true, err
	}
	value, err := DecodeKerberosString(inner.Content)
	if err != nil {
		return "", true, decodeError(inner.Offset, field, err)
	}
	return value, true, nil
}

func readContextTime(c *sequenceCursor, number uint64, required bool, field string) (time.Time, bool, error) {
	tlv, present, err := c.takeContext(number, required, field)
	if err != nil || !present {
		return time.Time{}, false, err
	}
	inner, err := contextInner(tlv, TagGeneralizedTime, false, field)
	if err != nil {
		return time.Time{}, true, err
	}
	value, err := DecodeGeneralizedTime(inner.Content)
	if err != nil {
		return time.Time{}, true, decodeError(inner.Offset, field, err)
	}
	return value, true, nil
}

func readContextOctet(c *sequenceCursor, number uint64, required bool, field string) ([]byte, bool, error) {
	tlv, present, err := c.takeContext(number, required, field)
	if err != nil || !present {
		return nil, false, err
	}
	inner, err := contextInner(tlv, TagOctetString, false, field)
	if err != nil {
		return nil, true, err
	}
	return inner.Content, true, nil
}
