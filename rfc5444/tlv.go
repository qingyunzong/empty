package rfc5444

import (
	"sort"
)

// TLVInterval returns the effective inclusive address interval covered by t.
func TLVInterval(t TLV, numAddresses int) (start int, stop int, err error) {
	if numAddresses <= 0 {
		return 0, 0, parseErrorf("TLV", 0, "%w: address block contains no addresses", ErrInvalidLength)
	}
	switch t.IndexMode {
	case IndexAll:
		return 0, numAddresses - 1, nil
	case IndexSingle:
		if t.IndexStart < 0 || t.IndexStart >= numAddresses {
			return 0, 0, parseErrorf("TLV", 0, "%w: single index %d not in [0,%d]", ErrIndexRange, t.IndexStart, numAddresses-1)
		}
		return t.IndexStart, t.IndexStart, nil
	case IndexRange:
		if t.IndexStart < 0 || t.IndexStop < t.IndexStart || t.IndexStop >= numAddresses {
			return 0, 0, parseErrorf("TLV", 0, "%w: range [%d,%d] outside [0,%d]", ErrIndexRange, t.IndexStart, t.IndexStop, numAddresses-1)
		}
		return t.IndexStart, t.IndexStop, nil
	default:
		return 0, 0, parseErrorf("TLV", 0, "%w: unknown index mode %d", ErrInvalidTLV, t.IndexMode)
	}
}

func tlvFullType(t TLV) int {
	fullType := int(t.Type) << 8
	if t.HasTypeExtension {
		fullType |= int(t.TypeExtension)
	}
	return fullType
}

// ValidateAddressTLVIntervals enforces the task's same-type non-overlap rule.
func ValidateAddressTLVIntervals(tlvs []TLV, numAddresses int) error {
	type interval struct {
		start int
		stop  int
		pos   int
	}
	byType := make(map[int][]interval)
	for i := range tlvs {
		start, stop, err := TLVInterval(tlvs[i], numAddresses)
		if err != nil {
			return wrapParseError("Address TLV", 0, err)
		}
		key := tlvFullType(tlvs[i])
		byType[key] = append(byType[key], interval{start: start, stop: stop, pos: i})
	}

	for key, intervals := range byType {
		sort.Slice(intervals, func(i, j int) bool {
			if intervals[i].start != intervals[j].start {
				return intervals[i].start < intervals[j].start
			}
			return intervals[i].stop < intervals[j].stop
		})
		for i := 1; i < len(intervals); i++ {
			previous := intervals[i-1]
			current := intervals[i]
			if current.start <= previous.stop {
				return parseErrorf("Address TLV", current.pos,
					"%w: type 0x%04x intervals [%d,%d] and [%d,%d] overlap",
					ErrOverlappingTLV, key, previous.start, previous.stop, current.start, current.stop)
			}
		}
	}
	return nil
}

// EncodeTLVBlock encodes a complete <tlv-block>, including its 16-bit length.
func EncodeTLVBlock(tlvs []TLV, kind TLVKind, numAddresses int) ([]byte, error) {
	if kind == TLVKindAddress {
		if numAddresses <= 0 {
			return nil, parseErrorf("TLV block", 0, "%w: address count must be positive", ErrInvalidLength)
		}
		if numAddresses > int(^uint8(0)) {
			return nil, parseErrorf("TLV block", 0, "%w: address count %d exceeds num-addr uint8 range", ErrInvalidLength, numAddresses)
		}
		if err := ValidateAddressTLVIntervals(tlvs, numAddresses); err != nil {
			return nil, err
		}
	}

	var body []byte
	for i := range tlvs {
		encoded, err := encodeTLV(&tlvs[i], kind, numAddresses)
		if err != nil {
			return nil, wrapParseError("TLV", i, err)
		}
		body = append(body, encoded...)
	}
	if len(body) > int(^uint16(0)) {
		return nil, parseErrorf("TLV block", 0, "%w: TLV payload is %d octets", ErrTooLarge, len(body))
	}

	out := make([]byte, 0, 2+len(body))
	out = appendUint16(out, uint16(len(body)))
	out = append(out, body...)
	return out, nil
}

func encodeTLV(t *TLV, kind TLVKind, numAddresses int) ([]byte, error) {
	var flags byte
	if t.HasTypeExtension {
		flags |= TLVFlagTypeExtension
	}

	hasValue := t.HasValue || t.Value != nil
	var value []byte
	if hasValue {
		value = t.Value
		if value == nil {
			value = []byte{}
		}
	}

	if kind != TLVKindAddress {
		if t.IndexMode != IndexAll {
			return nil, parseErrorf("TLV", 1, "%w: index flags are forbidden in packet/message TLVs", ErrInvalidFlags)
		}
		if t.MultiValue {
			return nil, parseErrorf("TLV", 1, "%w: multi-value is forbidden in packet/message TLVs", ErrInvalidFlags)
		}
	} else {
		switch t.IndexMode {
		case IndexAll:
		case IndexSingle:
			flags |= TLVFlagSingleIndex
		case IndexRange:
			flags |= TLVFlagMultiIndex
		default:
			return nil, parseErrorf("TLV", 1, "%w: unknown index mode", ErrInvalidTLV)
		}
	}

	if hasValue {
		flags |= TLVFlagHasValue
	}
	extendedLength := t.ExtendedLength || len(value) > int(^uint8(0))
	if extendedLength {
		if !hasValue {
			return nil, parseErrorf("TLV", 1, "%w: thasextlen requires thasvalue", ErrInvalidFlags)
		}
		flags |= TLVFlagExtendedLength
	}
	if len(value) > int(^uint16(0)) {
		return nil, parseErrorf("TLV", 0, "%w: value length %d exceeds uint16", ErrTooLarge, len(value))
	}

	if t.MultiValue {
		if kind != TLVKindAddress || t.IndexMode != IndexRange || !hasValue {
			return nil, parseErrorf("TLV", 1, "%w: tismultivalue requires thasvalue and thasmultiindex", ErrInvalidFlags)
		}
		flags |= TLVFlagMultiValue
	}

	start, stop := 0, 0
	if kind == TLVKindAddress {
		var err error
		start, stop, err = TLVInterval(*t, numAddresses)
		if err != nil {
			return nil, err
		}
	}
	if t.MultiValue && len(value)%(stop-start+1) != 0 {
		return nil, parseErrorf("TLV", 0,
			"%w: multi-value length %d is not divisible by %d covered addresses",
			ErrInvalidTLV, len(value), stop-start+1)
	}

	out := []byte{t.Type, flags}
	if t.HasTypeExtension {
		out = append(out, t.TypeExtension)
	}
	if kind == TLVKindAddress {
		switch t.IndexMode {
		case IndexSingle:
			out = append(out, byte(start))
		case IndexRange:
			out = append(out, byte(start), byte(stop))
		}
	}

	if hasValue {
		if extendedLength {
			out = appendUint16(out, uint16(len(value)))
		} else {
			out = append(out, byte(len(value)))
		}
		out = append(out, value...)
	}
	return out, nil
}

// DecodeTLVBlock decodes a complete <tlv-block> from data. The returned
// consumed count includes the two-octet tlvs-length field.
func DecodeTLVBlock(data []byte, kind TLVKind, numAddresses int) (*TLVBlock, int, error) {
	if len(data) < 2 {
		return nil, 0, parseErrorf("TLV block", 0, "%w: need tlvs-length", ErrTruncated)
	}
	blockLength := int(uint16(data[0])<<8 | uint16(data[1]))
	if blockLength > len(data)-2 {
		return nil, 2, parseErrorf("TLV block", 2,
			"%w: tlvs-length %d exceeds available %d TLV octets", ErrTruncated, blockLength, len(data)-2)
	}

	body := data[2 : 2+blockLength]
	tlvs, err := decodeTLVs(body, kind, numAddresses)
	if err != nil {
		return nil, 2, err
	}
	if kind == TLVKindAddress {
		if err := ValidateAddressTLVIntervals(tlvs, numAddresses); err != nil {
			return nil, 2, err
		}
	}
	return &TLVBlock{Length: blockLength, TLVs: tlvs}, 2 + blockLength, nil
}

func decodeTLVs(data []byte, kind TLVKind, numAddresses int) ([]TLV, error) {
	var tlvs []TLV
	pos := 0
	for pos < len(data) {
		tlv, consumed, err := decodeTLV(data[pos:], kind, numAddresses)
		if err != nil {
			return nil, wrapParseError("TLV", pos, err)
		}
		tlvs = append(tlvs, tlv)
		pos += consumed
	}
	return tlvs, nil
}

func decodeTLV(data []byte, kind TLVKind, numAddresses int) (TLV, int, error) {
	r := wireReader{data: data}
	if _, err := r.readByte("TLV", 0); err != nil {
		return TLV{}, 0, err
	}
	tlvType := data[0]
	flags, err := r.readByte("TLV", 1)
	if err != nil {
		return TLV{}, 0, err
	}

	tlv := TLV{Type: tlvType, RawFlags: flags}
	hasTypeExt := flags&TLVFlagTypeExtension != 0
	hasSingleIndex := flags&TLVFlagSingleIndex != 0
	hasMultiIndex := flags&TLVFlagMultiIndex != 0
	hasValue := flags&TLVFlagHasValue != 0
	hasExtendedLength := flags&TLVFlagExtendedLength != 0
	isMultiValue := flags&TLVFlagMultiValue != 0

	if hasSingleIndex && hasMultiIndex {
		return TLV{}, r.pos, parseErrorf("TLV", 1, "%w: single-index and multi-index are mutually exclusive", ErrInvalidFlags)
	}
	if !hasValue && hasExtendedLength {
		return TLV{}, r.pos, parseErrorf("TLV", 1, "%w: thasextlen requires thasvalue", ErrInvalidFlags)
	}
	if kind != TLVKindAddress && (hasSingleIndex || hasMultiIndex || isMultiValue) {
		return TLV{}, r.pos, parseErrorf("TLV", 1, "%w: index/multi-value flags are only valid in Address TLV blocks", ErrInvalidFlags)
	}
	if isMultiValue && (!hasMultiIndex || !hasValue) {
		return TLV{}, r.pos, parseErrorf("TLV", 1,
			"%w: tismultivalue requires thasmultiindex and thasvalue", ErrInvalidFlags)
	}

	if hasTypeExt {
		ext, err := r.readByte("TLV type extension", 2)
		if err != nil {
			return TLV{}, r.pos, err
		}
		tlv.HasTypeExtension = true
		tlv.TypeExtension = ext
	}

	if kind == TLVKindAddress {
		if numAddresses <= 0 {
			return TLV{}, r.pos, parseErrorf("Address TLV", r.pos, "%w: address count must be positive", ErrInvalidLength)
		}
		switch {
		case hasSingleIndex:
			start, err := r.readByte("TLV index-start", r.pos)
			if err != nil {
				return TLV{}, r.pos, err
			}
			tlv.IndexMode = IndexSingle
			tlv.IndexStart = int(start)
			tlv.IndexStop = int(start)
		case hasMultiIndex:
			start, err := r.readByte("TLV index-start", r.pos)
			if err != nil {
				return TLV{}, r.pos, err
			}
			stop, err := r.readByte("TLV index-stop", r.pos)
			if err != nil {
				return TLV{}, r.pos, err
			}
			tlv.IndexMode = IndexRange
			tlv.IndexStart = int(start)
			tlv.IndexStop = int(stop)
		default:
			tlv.IndexMode = IndexAll
			tlv.IndexStart = 0
			tlv.IndexStop = numAddresses - 1
		}
		if _, _, err := TLVInterval(tlv, numAddresses); err != nil {
			return TLV{}, r.pos, err
		}
	}

	valueLength := 0
	if hasValue {
		if hasExtendedLength {
			length, err := r.readUint16("TLV length", r.pos)
			if err != nil {
				return TLV{}, r.pos, err
			}
			valueLength = int(length)
			tlv.ExtendedLength = true
		} else {
			length, err := r.readByte("TLV length", r.pos)
			if err != nil {
				return TLV{}, r.pos, err
			}
			valueLength = int(length)
		}
		value, err := r.readBytes("TLV value", r.pos, valueLength)
		if err != nil {
			return TLV{}, r.pos, err
		}
		tlv.HasValue = true
		tlv.Value = value
	}

	tlv.MultiValue = isMultiValue
	if isMultiValue {
		count := tlv.IndexStop - tlv.IndexStart + 1
		if valueLength%count != 0 {
			return TLV{}, r.pos, parseErrorf("TLV value", r.pos,
				"%w: multi-value length %d is not divisible by %d addresses",
				ErrInvalidTLV, valueLength, count)
		}
	}

	return tlv, r.pos, nil
}

// SplitMultiValue divides a decoded multi-value TLV into one value per
// covered address. For non-multi-value TLVs it returns the same Value for
// each address in the effective interval.
func (t TLV) SplitValues(numAddresses int) ([][]byte, error) {
	start, stop, err := TLVInterval(t, numAddresses)
	if err != nil {
		return nil, err
	}
	count := stop - start + 1
	if !t.MultiValue {
		values := make([][]byte, count)
		for i := range values {
			values[i] = t.Value
		}
		return values, nil
	}
	if len(t.Value)%count != 0 {
		return nil, parseErrorf("TLV value", 0,
			"%w: multi-value length %d is not divisible by %d addresses",
			ErrInvalidTLV, len(t.Value), count)
	}
	unit := len(t.Value) / count
	values := make([][]byte, count)
	for i := range values {
		values[i] = copyBytes(t.Value[i*unit : (i+1)*unit])
	}
	return values, nil
}
