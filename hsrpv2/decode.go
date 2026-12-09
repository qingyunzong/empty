package hsrpv2

import (
	"encoding/binary"
	"fmt"
)

// Parse decodes an HSRP version 2 datagram received over the given IP
// family. family must match the transport the bytes arrived on
// (FamilyIPv4 for UDP port 1985, FamilyIPv6 for UDP port 2029); a mismatch
// between that identifier and the virtual IP field in the Group State TLV
// is reported as ErrVirtualIP.
//
// Parse never indexes outside data: every TLV Length is proven to fit
// before the TLV value is read, and the final TLV must end exactly at the
// end of data. The returned Packet does not alias data.
func Parse(family Family, data []byte) (*Packet, error) {
	if family != FamilyIPv4 && family != FamilyIPv6 {
		return nil, fmt.Errorf("%w: %d", ErrFamily, family)
	}
	if len(data) > MaxPacketLen {
		return nil, fmt.Errorf("%w: %d > %d", ErrPacketTooLong, len(data), MaxPacketLen)
	}
	if len(data) < HeaderLen {
		return nil, fmt.Errorf("%w: %d < %d", ErrShortPacket, len(data), HeaderLen)
	}

	if data[0] != Version2 {
		return nil, fmt.Errorf("%w: got %d", ErrVersion, data[0])
	}
	opcode := Opcode(data[1])
	if !opcode.valid() {
		return nil, fmt.Errorf("%w: %d", ErrOpcode, opcode)
	}
	state := State(data[2])
	if !state.valid() {
		return nil, fmt.Errorf("%w: %d", ErrState, state)
	}
	headerGroup := data[3]
	ttl := data[4]
	if data[5] != 0 {
		return nil, fmt.Errorf("%w: header byte 5 = %#x", ErrReserved, data[5])
	}

	pkt := &Packet{
		Family:  family,
		Opcode:  opcode,
		State:   state,
		GroupID: headerGroup,
		TTL:     ttl,
	}

	off := HeaderLen
	haveGroup := false
	haveText := false
	haveMD5 := false

	for off < len(data) {
		if off+TLVHeaderLen > len(data) {
			return nil, fmt.Errorf("%w at offset %d", ErrTLVTruncated, off)
		}
		tlvType := TLVType(data[off])
		tlvLen := int(data[off+1])

		// A zero Length cannot describe even the 2-byte TLV header and is
		// always malformed; it must also be provably inside data.
		if tlvLen < TLVHeaderLen {
			return nil, fmt.Errorf("%w: type %d length %d", ErrTLVLength, tlvType, tlvLen)
		}
		if off+tlvLen > len(data) {
			return nil, fmt.Errorf("%w: type %d at offset %d needs %d bytes, have %d",
				ErrTLVTruncated, tlvType, off, tlvLen, len(data)-off)
		}

		value := data[off+TLVHeaderLen : off+tlvLen]
		switch tlvType {
		case TLVGroupState:
			if haveGroup {
				return nil, fmt.Errorf("%w: Group State", ErrDuplicateTLV)
			}
			if off != HeaderLen {
				return nil, fmt.Errorf("%w: Group State TLV must be first", ErrTLVOrder)
			}
			if tlvLen != GroupStateTLVLen {
				return nil, fmt.Errorf("%w: Group State length %d, want %d",
					ErrTLVLength, tlvLen, GroupStateTLVLen)
			}
			if err := parseGroupState(pkt, value); err != nil {
				return nil, err
			}
			haveGroup = true

		case TLVTextAuth:
			if !haveGroup {
				return nil, fmt.Errorf("%w: authentication before Group State", ErrTLVOrder)
			}
			if haveText || haveMD5 {
				return nil, fmt.Errorf("%w: authentication", ErrDuplicateTLV)
			}
			if tlvLen != TextAuthTLVLen {
				return nil, fmt.Errorf("%w: Text Authentication length %d, want %d",
					ErrAuthentication, tlvLen, TextAuthTLVLen)
			}
			pkt.TextAuth = &TextAuth{}
			copy(pkt.TextAuth.Secret[:], value)
			haveText = true

		case TLVMd5Auth:
			if !haveGroup {
				return nil, fmt.Errorf("%w: authentication before Group State", ErrTLVOrder)
			}
			if haveText || haveMD5 {
				return nil, fmt.Errorf("%w: authentication", ErrDuplicateTLV)
			}
			if tlvLen != Md5AuthTLVLen {
				return nil, fmt.Errorf("%w: MD5 Authentication length %d, want %d",
					ErrAuthentication, tlvLen, Md5AuthTLVLen)
			}
			if err := parseMD5Auth(pkt, value); err != nil {
				return nil, err
			}
			haveMD5 = true

		default:
			return nil, fmt.Errorf("%w: type %d", ErrUnknownTLV, tlvType)
		}

		off += tlvLen
	}

	if !haveGroup {
		return nil, ErrMissingGroup
	}
	// off == len(data) is guaranteed by the loop plus the per-TLV bounds
	// check; keep the explicit closure check to make the invariant local.
	if off != len(data) {
		return nil, fmt.Errorf("%w: %d byte(s) remain", ErrTrailingBytes, len(data)-off)
	}
	return pkt, nil
}

func parseGroupState(pkt *Packet, value []byte) error {
	// value is guaranteed to be 38 bytes by the fixed TLV length check.
	gs := &pkt.Group
	gs.HelloTime = binary.BigEndian.Uint32(value[0:4])
	gs.HoldTime = binary.BigEndian.Uint32(value[4:8])
	gs.Priority = value[8]
	gs.GroupID = value[9]
	if value[10] != 0 {
		return fmt.Errorf("%w: Group State byte 10 = %#x", ErrReserved, value[10])
	}
	if value[11] != 0 {
		return fmt.Errorf("%w: Group State byte 11 = %#x", ErrReserved, value[11])
	}
	copy(gs.VirtualIP[:], value[12:28])
	for i, b := range value[28:38] {
		if b != 0 {
			return fmt.Errorf("%w: Group State padding byte %d = %#x", ErrReserved, 28+i, b)
		}
	}

	if gs.HelloTime == 0 || gs.HoldTime <= gs.HelloTime {
		return fmt.Errorf("%w: HelloTime=%d HoldTime=%d",
			ErrTimer, gs.HelloTime, gs.HoldTime)
	}
	if gs.GroupID != pkt.GroupID {
		return fmt.Errorf("%w: header=%d Group State=%d",
			ErrGroupIDMismatch, pkt.GroupID, gs.GroupID)
	}

	switch pkt.Family {
	case FamilyIPv4:
		if !isZero(gs.VirtualIP[4:16]) {
			return fmt.Errorf("%w: IPv4 packet carries %d-byte address", ErrVirtualIP, 16)
		}
	case FamilyIPv6:
		if isZero(gs.VirtualIP[0:10]) && gs.VirtualIP[10] == 0xff && gs.VirtualIP[11] == 0xff {
			return fmt.Errorf("%w: IPv6 packet carries IPv4-mapped address %x", ErrVirtualIP, gs.VirtualIP)
		}
	}
	return nil
}

func parseMD5Auth(pkt *Packet, value []byte) error {
	// value is guaranteed to be 34 bytes by the fixed TLV length check.
	if value[0] != MD5Algorithm {
		return fmt.Errorf("%w: algorithm %d, want %d", ErrAuthentication, value[0], MD5Algorithm)
	}
	for i, b := range value[5:14] {
		if b != 0 {
			return fmt.Errorf("%w: MD5 reserved byte %d = %#x", ErrAuthentication, 5+i, b)
		}
	}
	md5 := &MD5Auth{
		Flags:      value[1],
		HashOffset: binary.BigEndian.Uint16(value[2:4]),
		KeyID:      value[4],
	}
	copy(md5.SourceIP[:], value[14:18])
	copy(md5.Digest[:], value[18:34])
	pkt.MD5Auth = md5
	return nil
}

func isZero(b []byte) bool {
	for _, x := range b {
		if x != 0 {
			return false
		}
	}
	return true
}
