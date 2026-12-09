package hsrpv2

import (
	"encoding/binary"
	"fmt"
)

// Marshal validates pkt and returns its canonical wire encoding.
func Marshal(pkt *Packet) ([]byte, error) {
	return MarshalAppend(nil, pkt)
}

// MarshalAppend validates pkt and appends its canonical wire encoding to
// dst, returning the updated slice. It never grows the slice beyond
// MaxPacketLen and does not retain pkt-derived pointers in the result.
func MarshalAppend(dst []byte, pkt *Packet) ([]byte, error) {
	if pkt == nil {
		return nil, fmt.Errorf("%w: nil packet", ErrShortPacket)
	}
	if err := validatePacket(pkt); err != nil {
		return nil, err
	}

	total := MinPacketLen
	if pkt.TextAuth != nil {
		total += TextAuthTLVLen
	}
	if pkt.MD5Auth != nil {
		total += Md5AuthTLVLen
	}

	startLen := len(dst)
	out := make([]byte, startLen, startLen+total)
	copy(out, dst)

	out = append(out,
		Version2,
		byte(pkt.Opcode),
		byte(pkt.State),
		pkt.GroupID,
		pkt.TTL,
		0, // header reserved
	)

	out = append(out, byte(TLVGroupState), byte(GroupStateTLVLen))
	out = binary.BigEndian.AppendUint32(out, pkt.Group.HelloTime)
	out = binary.BigEndian.AppendUint32(out, pkt.Group.HoldTime)
	out = append(out, pkt.Group.Priority, pkt.Group.GroupID, 0, 0)
	out = append(out, pkt.Group.VirtualIP[:]...)
	out = append(out, make([]byte, 10)...)

	if pkt.TextAuth != nil {
		out = append(out, byte(TLVTextAuth), byte(TextAuthTLVLen))
		out = append(out, pkt.TextAuth.Secret[:]...)
	}
	if pkt.MD5Auth != nil {
		md5 := pkt.MD5Auth
		out = append(out, byte(TLVMd5Auth), byte(Md5AuthTLVLen))
		out = append(out, MD5Algorithm, md5.Flags)
		out = binary.BigEndian.AppendUint16(out, md5.HashOffset)
		out = append(out, md5.KeyID)
		out = append(out, make([]byte, 9)...)
		out = append(out, md5.SourceIP[:]...)
		out = append(out, md5.Digest[:]...)
	}

	if len(out) != cap(out) || len(out) != startLen+total {
		// Unreachable: total is derived from the same TLV selections.
		return nil, fmt.Errorf("%w: internal length mismatch %d != %d", ErrTLVLength, len(out), startLen+total)
	}
	return out, nil
}

func validatePacket(pkt *Packet) error {
	if pkt.Family != FamilyIPv4 && pkt.Family != FamilyIPv6 {
		return fmt.Errorf("%w: %d", ErrFamily, pkt.Family)
	}
	if !pkt.Opcode.valid() {
		return fmt.Errorf("%w: %d", ErrOpcode, pkt.Opcode)
	}
	if !pkt.State.valid() {
		return fmt.Errorf("%w: %d", ErrState, pkt.State)
	}
	if pkt.TextAuth != nil && pkt.MD5Auth != nil {
		return fmt.Errorf("%w: Text and MD5 authentication are mutually exclusive", ErrAuthentication)
	}

	gs := &pkt.Group
	if gs.HelloTime == 0 || gs.HoldTime <= gs.HelloTime {
		return fmt.Errorf("%w: HelloTime=%d HoldTime=%d", ErrTimer, gs.HelloTime, gs.HoldTime)
	}
	if gs.GroupID != pkt.GroupID {
		return fmt.Errorf("%w: header=%d Group State=%d",
			ErrGroupIDMismatch, pkt.GroupID, gs.GroupID)
	}

	switch pkt.Family {
	case FamilyIPv4:
		if !isZero(gs.VirtualIP[4:16]) {
			return fmt.Errorf("%w: IPv4 requires zero bytes 4:16", ErrVirtualIP)
		}
	case FamilyIPv6:
		if isZero(gs.VirtualIP[0:10]) && gs.VirtualIP[10] == 0xff && gs.VirtualIP[11] == 0xff {
			return fmt.Errorf("%w: IPv6 rejects IPv4-mapped address", ErrVirtualIP)
		}
	}

	return nil
}
