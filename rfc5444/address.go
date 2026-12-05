package rfc5444

import (
	"net"
)

// NewAddressObject creates an address object with an explicit prefix length.
// A prefix length of 8*len(address) represents a full address.
func NewAddressObject(address []byte, prefixLength int) AddressObject {
	return AddressObject{
		Address:         copyBytes(address),
		PrefixLength:    prefixLength,
		HasPrefixLength: true,
	}
}

// NewFullAddressObject creates an address object without explicit prefix
// fields, which RFC 5444 treats as having prefix length 8*addressLength.
func NewFullAddressObject(address []byte) AddressObject {
	return AddressObject{Address: copyBytes(address)}
}

// NewAddressBlock builds an AddressBlock from raw address octets.
//
// If prefixLengths is nil, no prefix-length fields are emitted. If it has
// one element, all addresses share that prefix. Otherwise it must contain
// one prefix length per address. Address lengths must all be equal and in
// [1,16]; use 4 bytes for IPv4 and 16 bytes for IPv6 or IPv4-mapped IPv6.
func NewAddressBlock(addresses [][]byte, prefixLengths []int) (*AddressBlock, error) {
	if len(addresses) == 0 {
		return nil, parseErrorf("AddressBlock", 0, "%w: num-addr must not be zero", ErrInvalidAddress)
	}
	addrLen := len(addresses[0])
	if addrLen < 1 || addrLen > MaxAddressLength {
		return nil, parseErrorf("AddressBlock", 0, "%w: address length %d is outside [1,16]", ErrInvalidAddress, addrLen)
	}

	objects := make([]AddressObject, len(addresses))
	for i, address := range addresses {
		if len(address) != addrLen {
			return nil, parseErrorf("AddressBlock", 0,
				"%w: address %d has length %d, want %d", ErrInvalidAddress, i, len(address), addrLen)
		}
		objects[i] = NewFullAddressObject(address)
	}

	block := &AddressBlock{AddressLength: addrLen, Objects: objects}
	switch len(prefixLengths) {
	case 0:
		block.PrefixEncoding = PrefixAuto
	case 1:
		if prefixLengths[0] < 0 || prefixLengths[0] > 8*addrLen {
			return nil, parseErrorf("AddressBlock", 0, "%w: prefix length %d outside [0,%d]",
				ErrInvalidPrefix, prefixLengths[0], 8*addrLen)
		}
		block.PrefixEncoding = PrefixSingle
		block.SinglePrefixLength = uint8(prefixLengths[0])
		for i := range objects {
			objects[i].PrefixLength = prefixLengths[0]
			objects[i].HasPrefixLength = true
		}
	case len(addresses):
		block.PrefixEncoding = PrefixMultiple
		block.PrefixLengths = make([]uint8, len(prefixLengths))
		for i, prefix := range prefixLengths {
			if prefix < 0 || prefix > 8*addrLen {
				return nil, parseErrorf("AddressBlock", 0, "%w: prefix length %d outside [0,%d]",
					ErrInvalidPrefix, prefix, 8*addrLen)
			}
			block.PrefixLengths[i] = uint8(prefix)
			objects[i].PrefixLength = prefix
			objects[i].HasPrefixLength = true
		}
	default:
		return nil, parseErrorf("AddressBlock", 0,
			"%w: prefix lengths count %d must be 0, 1, or %d", ErrInvalidPrefix, len(prefixLengths), len(addresses))
	}
	return block, nil
}

// IPv4Bytes returns the 4-octet IPv4 form of ip.
func IPv4Bytes(ip net.IP) ([]byte, error) {
	v4 := ip.To4()
	if v4 == nil {
		return nil, parseErrorf("IPv4", 0, "%w: %q is not an IPv4 address", ErrInvalidAddress, ip.String())
	}
	return copyBytes(v4), nil
}

// IPv6Bytes returns the 16-octet IPv6 form of ip. IPv4 addresses are
// represented as IPv4-mapped IPv6 addresses, as permitted by RFC 5444.
func IPv6Bytes(ip net.IP) ([]byte, error) {
	v6 := ip.To16()
	if v6 == nil {
		return nil, parseErrorf("IPv6", 0, "%w: invalid IP address", ErrInvalidAddress)
	}
	return copyBytes(v6), nil
}

// DecodeAddressBlock parses one <address-block> without its following TLV
// block. It returns the block and the number of consumed octets.
func DecodeAddressBlock(data []byte, addressLength int) (*AddressBlock, int, error) {
	block, consumed, err := parseAddressBlock(data, addressLength)
	if err != nil {
		return nil, 0, err
	}
	return block, consumed, nil
}

// DecodeAddressBlockWithTLVs parses an AddressBlock and its immediately
// following Address Block TLV block.
func DecodeAddressBlockWithTLVs(data []byte, addressLength int) (*AddressBlock, int, error) {
	block, consumed, err := parseAddressBlock(data, addressLength)
	if err != nil {
		return nil, 0, err
	}
	tlvBlock, tlvConsumed, err := DecodeTLVBlock(data[consumed:], TLVKindAddress, len(block.Objects))
	if err != nil {
		return nil, consumed + tlvConsumed, err
	}
	block.TLVs = tlvBlock.TLVs
	return block, consumed + tlvConsumed, nil
}

func parseAddressBlock(data []byte, addressLength int) (*AddressBlock, int, error) {
	if addressLength < 1 || addressLength > MaxAddressLength {
		return nil, 0, parseErrorf("AddressBlock", 0, "%w: address length %d outside [1,16]",
			ErrInvalidAddress, addressLength)
	}
	if len(data) < 2 {
		return nil, 0, parseErrorf("AddressBlock", 0, "%w: need num-addr and addr-flags", ErrTruncated)
	}

	numAddresses := int(data[0])
	flags := data[1]
	if numAddresses == 0 {
		return nil, 1, parseErrorf("AddressBlock", 0, "%w: num-addr MUST NOT be zero", ErrInvalidAddress)
	}

	hasHead := flags&AddressFlagHasHead != 0
	hasFullTail := flags&AddressFlagHasFullTail != 0
	hasZeroTail := flags&AddressFlagHasZeroTail != 0
	hasSinglePrefix := flags&AddressFlagHasSinglePrefix != 0
	hasMultiplePrefix := flags&AddressFlagHasMultiplePrefix != 0

	if hasFullTail && hasZeroTail {
		return nil, 1, parseErrorf("AddressBlock", 1,
			"%w: ahasfulltail and ahaszerotail are mutually exclusive", ErrInvalidFlags)
	}
	if hasSinglePrefix && hasMultiplePrefix {
		return nil, 1, parseErrorf("AddressBlock", 1,
			"%w: ahassingleprelen and ahasmultiprelen are mutually exclusive", ErrInvalidFlags)
	}

	r := wireReader{data: data, pos: 2}
	block := &AddressBlock{
		AddressLength: addressLength,
		Flags:         flags,
		HasHead:       hasHead,
		TailMode:      TailNone,
	}

	if hasHead {
		headLength, err := r.readByte("head-length", r.pos)
		if err != nil {
			return nil, r.pos, err
		}
		block.HeadLength = int(headLength)
		block.Head, err = r.readBytes("head", r.pos, block.HeadLength)
		if err != nil {
			return nil, r.pos, err
		}
	}

	if hasFullTail || hasZeroTail {
		tailLength, err := r.readByte("tail-length", r.pos)
		if err != nil {
			return nil, r.pos, err
		}
		block.TailLength = int(tailLength)
		if hasFullTail {
			block.TailMode = TailFull
			block.Tail, err = r.readBytes("tail", r.pos, block.TailLength)
			if err != nil {
				return nil, r.pos, err
			}
		} else {
			block.TailMode = TailZero
		}
	}

	// The task's strict syntactic rule requires at least one Mid octet.
	if block.HeadLength+block.TailLength >= addressLength {
		return nil, r.pos, parseErrorf("AddressBlock", r.pos,
			"%w: head-length + tail-length (%d) must be < addr_len (%d)",
			ErrInvalidLength, block.HeadLength+block.TailLength, addressLength)
	}
	midLength := addressLength - block.HeadLength - block.TailLength
	midData, err := r.readBytes("mid", r.pos, numAddresses*midLength)
	if err != nil {
		return nil, r.pos, err
	}

	maxPrefix := 8 * addressLength
	prefixes := make([]int, numAddresses)
	switch {
	case hasSinglePrefix:
		prefix, err := r.readByte("prefix-length", r.pos)
		if err != nil {
			return nil, r.pos, err
		}
		if int(prefix) > maxPrefix {
			return nil, r.pos, parseErrorf("prefix-length", r.pos,
				"%w: %d > 8*address-length (%d)", ErrInvalidPrefix, prefix, maxPrefix)
		}
		block.PrefixEncoding = PrefixSingle
		block.SinglePrefixLength = prefix
		for i := range prefixes {
			prefixes[i] = int(prefix)
		}
	case hasMultiplePrefix:
		block.PrefixEncoding = PrefixMultiple
		block.PrefixLengths = make([]uint8, numAddresses)
		for i := 0; i < numAddresses; i++ {
			prefix, err := r.readByte("prefix-length", r.pos)
			if err != nil {
				return nil, r.pos, err
			}
			if int(prefix) > maxPrefix {
				return nil, r.pos, parseErrorf("prefix-length", r.pos,
					"%w: prefix %d at index %d > %d", ErrInvalidPrefix, prefix, i, maxPrefix)
			}
			block.PrefixLengths[i] = prefix
			prefixes[i] = int(prefix)
		}
	default:
		block.PrefixEncoding = PrefixOmit
		for i := range prefixes {
			prefixes[i] = maxPrefix
		}
	}

	block.Objects = make([]AddressObject, numAddresses)
	zeroTail := make([]byte, block.TailLength)
	for i := 0; i < numAddresses; i++ {
		address := make([]byte, 0, addressLength)
		address = append(address, block.Head...)
		midStart := i * midLength
		address = append(address, midData[midStart:midStart+midLength]...)
		if block.TailMode == TailZero {
			address = append(address, zeroTail...)
		} else {
			address = append(address, block.Tail...)
		}
		if len(address) != addressLength {
			return nil, r.pos, parseErrorf("AddressBlock", r.pos,
				"%w: reconstructed address %d has length %d", ErrInvalidAddress, i, len(address))
		}

		hasExplicitPrefix := hasSinglePrefix || hasMultiplePrefix
		block.Objects[i] = AddressObject{
			Address:         address,
			PrefixLength:    prefixes[i],
			HasPrefixLength: hasExplicitPrefix,
		}
	}

	return block, r.pos, nil
}

// Encode encodes only the RFC 5444 <address-block> element. Its attached TLV
// block is encoded by Message.Encode or EncodeTLVBlock.
func (ab *AddressBlock) Encode() ([]byte, error) {
	if ab == nil {
		return nil, parseErrorf("AddressBlock", 0, "%w: nil block", ErrInvalidAddress)
	}
	addressLength := ab.AddressLength
	if addressLength == 0 && len(ab.Objects) > 0 {
		addressLength = len(ab.Objects[0].Address)
	}
	if addressLength < 1 || addressLength > MaxAddressLength {
		return nil, parseErrorf("AddressBlock", 0, "%w: address length %d outside [1,16]",
			ErrInvalidAddress, addressLength)
	}
	numAddresses := len(ab.Objects)
	if numAddresses == 0 {
		return nil, parseErrorf("AddressBlock", 0, "%w: num-addr must not be zero", ErrInvalidAddress)
	}
	if numAddresses > int(^uint8(0)) {
		return nil, parseErrorf("AddressBlock", 0, "%w: num-addr %d exceeds 255", ErrInvalidLength, numAddresses)
	}

	addresses := make([][]byte, numAddresses)
	for i, object := range ab.Objects {
		if len(object.Address) != addressLength {
			return nil, parseErrorf("AddressBlock", 0,
				"%w: object %d address length %d, want %d", ErrInvalidAddress, i, len(object.Address), addressLength)
		}
		addresses[i] = object.Address
		if object.HasPrefixLength && (object.PrefixLength < 0 || object.PrefixLength > 8*addressLength) {
			return nil, parseErrorf("AddressBlock", 0,
				"%w: object %d prefix %d outside [0,%d]", ErrInvalidPrefix, i, object.PrefixLength, 8*addressLength)
		}
	}

	prefixMode, singlePrefix, multiplePrefixes, err := ab.planPrefixes(addressLength)
	if err != nil {
		return nil, err
	}
	plan, err := planCompression(addresses, addressLength)
	if err != nil {
		return nil, err
	}

	flags := byte(0)
	if plan.headLength > 0 {
		flags |= AddressFlagHasHead
	}
	switch plan.tailMode {
	case TailFull:
		flags |= AddressFlagHasFullTail
	case TailZero:
		flags |= AddressFlagHasZeroTail
	}
	switch prefixMode {
	case PrefixSingle:
		flags |= AddressFlagHasSinglePrefix
	case PrefixMultiple:
		flags |= AddressFlagHasMultiplePrefix
	}

	out := make([]byte, 0, 2+addressLength*numAddresses)
	out = append(out, byte(numAddresses), flags)
	if plan.headLength > 0 {
		out = append(out, byte(plan.headLength))
		out = append(out, plan.head...)
	}
	if plan.tailMode == TailFull || plan.tailMode == TailZero {
		out = append(out, byte(plan.tailLength))
		if plan.tailMode == TailFull {
			out = append(out, plan.tail...)
		}
	}

	midLength := addressLength - plan.headLength - plan.tailLength
	for i, address := range addresses {
		midStart := plan.headLength
		midEnd := midStart + midLength
		out = append(out, address[midStart:midEnd]...)
		_ = i
	}

	switch prefixMode {
	case PrefixSingle:
		out = append(out, singlePrefix)
	case PrefixMultiple:
		out = append(out, multiplePrefixes...)
	}

	return out, nil
}

// EncodeWithTLVBlock encodes the address block followed by its Address TLV
// Block.
func (ab *AddressBlock) EncodeWithTLVBlock() ([]byte, error) {
	addressBytes, err := ab.Encode()
	if err != nil {
		return nil, err
	}
	tlvBytes, err := EncodeTLVBlock(ab.TLVs, TLVKindAddress, len(ab.Objects))
	if err != nil {
		return nil, err
	}
	return append(addressBytes, tlvBytes...), nil
}

func (ab *AddressBlock) planPrefixes(addressLength int) (PrefixEncoding, uint8, []uint8, error) {
	maxPrefix := uint8(8 * addressLength)
	normalized := make([]uint8, len(ab.Objects))
	for i, object := range ab.Objects {
		if object.HasPrefixLength {
			normalized[i] = uint8(object.PrefixLength)
		} else {
			normalized[i] = maxPrefix
		}
	}

	switch ab.PrefixEncoding {
	case PrefixOmit:
		return PrefixOmit, 0, nil, nil
	case PrefixSingle:
		prefix := normalized[0]
		for _, candidate := range normalized[1:] {
			if candidate != prefix {
				return 0, 0, nil, parseErrorf("AddressBlock", 0,
					"%w: PrefixSingle requires equal prefix lengths", ErrInvalidPrefix)
			}
		}
		return PrefixSingle, prefix, nil, nil
	case PrefixMultiple:
		return PrefixMultiple, 0, normalized, nil
	case PrefixAuto:
		allMaximum := true
		allEqual := true
		for i, prefix := range normalized {
			if prefix != maxPrefix {
				allMaximum = false
			}
			if prefix != normalized[0] {
				allEqual = false
			}
			_ = i
		}
		switch {
		case allMaximum:
			return PrefixOmit, 0, nil, nil
		case allEqual:
			return PrefixSingle, normalized[0], nil, nil
		default:
			return PrefixMultiple, 0, normalized, nil
		}
	default:
		return 0, 0, nil, parseErrorf("AddressBlock", 0, "%w: unknown prefix encoding %d",
			ErrInvalidFlags, ab.PrefixEncoding)
	}
}

type compressionPlan struct {
	headLength int
	head       []byte
	tailMode   TailMode
	tailLength int
	tail       []byte
	cost       int
}

func planCompression(addresses [][]byte, addressLength int) (compressionPlan, error) {
	numAddresses := len(addresses)
	maxCommonHead := 0
	for maxCommonHead < addressLength {
		value := addresses[0][maxCommonHead]
		common := true
		for _, address := range addresses[1:] {
			if address[maxCommonHead] != value {
				common = false
				break
			}
		}
		if !common {
			break
		}
		maxCommonHead++
	}

	maxCommonTail := 0
	for maxCommonTail < addressLength {
		index := addressLength - 1 - maxCommonTail
		value := addresses[0][index]
		common := true
		for _, address := range addresses[1:] {
			if address[index] != value {
				common = false
				break
			}
		}
		if !common {
			break
		}
		maxCommonTail++
	}

	maxZeroTail := 0
	for maxZeroTail < addressLength {
		index := addressLength - 1 - maxZeroTail
		allZero := true
		for _, address := range addresses {
			if address[index] != 0 {
				allZero = false
				break
			}
		}
		if !allZero {
			break
		}
		maxZeroTail++
	}

	best := compressionPlan{tailMode: TailNone, cost: int(^uint(0) >> 1)}
	consider := func(headLength int, tailMode TailMode, tailLength int) {
		if headLength < 0 || headLength > maxCommonHead {
			return
		}
		if tailLength < 0 {
			return
		}
		switch tailMode {
		case TailNone:
			if tailLength != 0 {
				return
			}
		case TailFull:
			if tailLength > maxCommonTail {
				return
			}
		case TailZero:
			if tailLength > maxZeroTail {
				return
			}
		default:
			return
		}
		if headLength+tailLength >= addressLength {
			return
		}

		midLength := addressLength - headLength - tailLength
		cost := numAddresses * midLength
		if headLength > 0 {
			cost += 1 + headLength // head-length field plus Head octets
		}
		switch tailMode {
		case TailFull:
			if tailLength > 0 {
				cost += 1 + tailLength // tail-length field plus Tail octets
			}
		case TailZero:
			if tailLength > 0 {
				cost += 1 // tail-length field; zero Tail is omitted
			}
		}

		compressedSpan := headLength + tailLength
		bestSpan := best.headLength + best.tailLength
		if cost < best.cost ||
			(cost == best.cost && (headLength > best.headLength ||
				(headLength == best.headLength && compressedSpan > bestSpan))) {
			plan := compressionPlan{
				headLength: headLength,
				tailMode:   tailMode,
				tailLength: tailLength,
				cost:       cost,
			}
			if headLength > 0 {
				plan.head = copyBytes(addresses[0][:headLength])
			}
			if tailMode == TailFull && tailLength > 0 {
				plan.tail = copyBytes(addresses[0][addressLength-tailLength:])
			}
			best = plan
		}
	}

	for headLength := 0; headLength < addressLength; headLength++ {
		if headLength > maxCommonHead {
			break
		}
		maxTailForHead := addressLength - 1 - headLength
		consider(headLength, TailNone, 0)
		for tailLength := 1; tailLength <= minInt(maxCommonTail, maxTailForHead); tailLength++ {
			consider(headLength, TailFull, tailLength)
		}
		for tailLength := 1; tailLength <= minInt(maxZeroTail, maxTailForHead); tailLength++ {
			consider(headLength, TailZero, tailLength)
		}
	}

	if best.cost == int(^uint(0)>>1) {
		return compressionPlan{}, parseErrorf("AddressBlock", 0, "%w: unable to plan compression", ErrInvalidAddress)
	}
	return best, nil
}

func minInt(a, b int) int {
	if a < b {
		return a
	}
	return b
}
