package lspping

import (
	"encoding/binary"
	"errors"
	"fmt"
	"net/netip"
)

// Target FEC Stack sub-TLV types (RFC 8029, Section 3.2).
const (
	FECTypeLDPv4Prefix     uint16 = 1
	FECTypeLDPv6Prefix     uint16 = 2
	FECTypeRSVPv4LSP       uint16 = 3
	FECTypeRSVPv6LSP       uint16 = 4
	FECTypeVPNv4Prefix     uint16 = 5
	FECTypeVPNv6Prefix     uint16 = 6
	FECTypeL2VPNEndpoint   uint16 = 7
	FECTypeBGPv4Prefix     uint16 = 8
	FECTypeBGPv6Prefix     uint16 = 9
	FECTypeGenericv4Prefix uint16 = 10
	FECTypeGenericv6Prefix uint16 = 11
	FECTypeNil             uint16 = 12
)

// fecValueLenByType lists the exact value length each fixed-size FEC
// sub-TLV type must declare (RFC 8029, Sections 3.2.1-3.2.9).
var fecValueLenByType = map[uint16]int{
	FECTypeLDPv4Prefix:     5,  // IPv4 prefix + prefix length
	FECTypeLDPv6Prefix:     17, // IPv6 prefix + prefix length
	FECTypeRSVPv4LSP:       20,
	FECTypeRSVPv6LSP:       56,
	FECTypeVPNv4Prefix:     13, // RD + IPv4 prefix + prefix length
	FECTypeVPNv6Prefix:     25, // RD + IPv6 prefix + prefix length
	FECTypeL2VPNEndpoint:   14, // RD + VE IDs + encapsulation
	FECTypeBGPv4Prefix:     5,
	FECTypeBGPv6Prefix:     17,
	FECTypeGenericv4Prefix: 5,
	FECTypeGenericv6Prefix: 17,
	FECTypeNil:             4,
}

// Errors returned while validating FEC sub-TLVs.
var (
	ErrFECLength     = errors.New("lspping: FEC sub-TLV length mismatch")
	ErrFECPrefixLen  = errors.New("lspping: FEC prefix length out of range")
	ErrFECAddrFamily = errors.New("lspping: FEC address family mismatch")
)

// FEC is one parsed entry of the Target FEC Stack. Only the fields
// relevant to Type are populated. Raw aliases the decoder input buffer
// and is set only for sub-TLV types not assigned by RFC 8029.
type FEC struct {
	Type uint16

	// Prefix FECs: LDP, BGP labeled and Generic IPv4/IPv6 prefixes,
	// and (with RouteDistinguisher) VPN IPv4/IPv6 prefixes.
	Prefix             netip.Prefix
	RouteDistinguisher uint64

	// RSVP-TE LSP FECs (IPv4 and IPv6).
	TunnelEndpoint   netip.Addr
	TunnelID         uint16
	ExtendedTunnelID netip.Addr
	SenderAddress    netip.Addr
	LSPID            uint16

	// L2 VPN endpoint FEC.
	SenderVEID    uint16
	ReceiverVEID  uint16
	Encapsulation uint16

	// Nil FEC: raw 4-octet label stack entry.
	Label uint32

	// Raw carries the value of unrecognized sub-TLV types.
	Raw []byte
}

// parseFEC validates and decodes one FEC sub-TLV value. val must be
// exactly the declared value (padding already stripped by the caller).
func parseFEC(typ uint16, val []byte) (FEC, error) {
	fec := FEC{Type: typ}
	want, known := fecValueLenByType[typ]
	if !known {
		// Unassigned sub-TLV type: bounds were already checked by the
		// caller; keep the raw value for inspection.
		fec.Raw = val
		return fec, nil
	}
	if len(val) != want {
		return fec, fmt.Errorf("%w: type %d declares %d octets, need %d",
			ErrFECLength, typ, len(val), want)
	}

	switch typ {
	case FECTypeLDPv4Prefix, FECTypeBGPv4Prefix, FECTypeGenericv4Prefix:
		p, err := parsePrefix(val[0:4], val[4], 32)
		if err != nil {
			return fec, err
		}
		fec.Prefix = p
	case FECTypeLDPv6Prefix, FECTypeBGPv6Prefix, FECTypeGenericv6Prefix:
		p, err := parsePrefix(val[0:16], val[16], 128)
		if err != nil {
			return fec, err
		}
		fec.Prefix = p
	case FECTypeVPNv4Prefix:
		p, err := parsePrefix(val[8:12], val[12], 32)
		if err != nil {
			return fec, err
		}
		fec.RouteDistinguisher = binary.BigEndian.Uint64(val[0:8])
		fec.Prefix = p
	case FECTypeVPNv6Prefix:
		p, err := parsePrefix(val[8:24], val[24], 128)
		if err != nil {
			return fec, err
		}
		fec.RouteDistinguisher = binary.BigEndian.Uint64(val[0:8])
		fec.Prefix = p
	case FECTypeRSVPv4LSP:
		fec.TunnelEndpoint = netip.AddrFrom4([4]byte(val[0:4]))
		fec.TunnelID = binary.BigEndian.Uint16(val[6:8])
		fec.ExtendedTunnelID = netip.AddrFrom4([4]byte(val[8:12]))
		fec.SenderAddress = netip.AddrFrom4([4]byte(val[12:16]))
		fec.LSPID = binary.BigEndian.Uint16(val[18:20])
	case FECTypeRSVPv6LSP:
		fec.TunnelEndpoint = netip.AddrFrom16([16]byte(val[0:16]))
		fec.TunnelID = binary.BigEndian.Uint16(val[18:20])
		fec.ExtendedTunnelID = netip.AddrFrom16([16]byte(val[20:36]))
		fec.SenderAddress = netip.AddrFrom16([16]byte(val[36:52]))
		fec.LSPID = binary.BigEndian.Uint16(val[54:56])
	case FECTypeL2VPNEndpoint:
		fec.RouteDistinguisher = binary.BigEndian.Uint64(val[0:8])
		fec.SenderVEID = binary.BigEndian.Uint16(val[8:10])
		fec.ReceiverVEID = binary.BigEndian.Uint16(val[10:12])
		fec.Encapsulation = binary.BigEndian.Uint16(val[12:14])
	case FECTypeNil:
		fec.Label = binary.BigEndian.Uint32(val[0:4])
	}
	return fec, nil
}

// parsePrefix builds a netip.Prefix from raw address octets and a prefix
// length, rejecting lengths beyond the address family bit count.
func parsePrefix(addr []byte, plen uint8, bits int) (netip.Prefix, error) {
	if int(plen) > bits {
		return netip.Prefix{}, fmt.Errorf("%w: %d exceeds %d", ErrFECPrefixLen, plen, bits)
	}
	var a netip.Addr
	if bits == 32 {
		a = netip.AddrFrom4([4]byte(addr))
	} else {
		a = netip.AddrFrom16([16]byte(addr))
	}
	return netip.PrefixFrom(a, int(plen)), nil
}

// fecValueLen returns the value length fec will occupy on the wire,
// validating its fields.
func fecValueLen(fec *FEC) (int, error) {
	want, known := fecValueLenByType[fec.Type]
	if !known {
		return len(fec.Raw), nil
	}
	switch fec.Type {
	case FECTypeLDPv4Prefix, FECTypeBGPv4Prefix, FECTypeGenericv4Prefix,
		FECTypeVPNv4Prefix:
		if err := checkPrefix(fec.Prefix, true); err != nil {
			return 0, err
		}
	case FECTypeLDPv6Prefix, FECTypeBGPv6Prefix, FECTypeGenericv6Prefix,
		FECTypeVPNv6Prefix:
		if err := checkPrefix(fec.Prefix, false); err != nil {
			return 0, err
		}
	case FECTypeRSVPv4LSP:
		if !fec.TunnelEndpoint.Is4() || !fec.SenderAddress.Is4() || !fec.ExtendedTunnelID.Is4() {
			return 0, fmt.Errorf("%w: RSVP IPv4 LSP requires IPv4 addresses", ErrFECAddrFamily)
		}
	case FECTypeRSVPv6LSP:
		if !fec.TunnelEndpoint.Is6() || !fec.SenderAddress.Is6() || !fec.ExtendedTunnelID.Is6() {
			return 0, fmt.Errorf("%w: RSVP IPv6 LSP requires IPv6 addresses", ErrFECAddrFamily)
		}
	}
	return want, nil
}

func checkPrefix(p netip.Prefix, v4 bool) error {
	if !p.IsValid() {
		return fmt.Errorf("%w: invalid prefix", ErrFECPrefixLen)
	}
	if v4 && !p.Addr().Is4() {
		return fmt.Errorf("%w: IPv4 FEC with non-IPv4 prefix", ErrFECAddrFamily)
	}
	if !v4 && !p.Addr().Is6() {
		return fmt.Errorf("%w: IPv6 FEC with non-IPv6 prefix", ErrFECAddrFamily)
	}
	return nil
}

// marshalFEC writes one FEC sub-TLV (header, value, zero padding) into
// buf, which must be large enough, and returns the number of octets
// written including padding.
func marshalFEC(buf []byte, fec *FEC) (int, error) {
	l, err := fecValueLen(fec)
	if err != nil {
		return 0, err
	}
	binary.BigEndian.PutUint16(buf[0:2], fec.Type)
	binary.BigEndian.PutUint16(buf[2:4], uint16(l))
	val := buf[4 : 4+l]

	switch fec.Type {
	case FECTypeLDPv4Prefix, FECTypeBGPv4Prefix, FECTypeGenericv4Prefix,
		FECTypeLDPv6Prefix, FECTypeBGPv6Prefix, FECTypeGenericv6Prefix,
		FECTypeVPNv4Prefix, FECTypeVPNv6Prefix:
		off := 0
		if fec.Type == FECTypeVPNv4Prefix || fec.Type == FECTypeVPNv6Prefix {
			binary.BigEndian.PutUint64(val[0:8], fec.RouteDistinguisher)
			off = 8
		}
		a := fec.Prefix.Addr()
		if a.Is4() {
			b := a.As4()
			copy(val[off:], b[:])
			val[off+4] = byte(fec.Prefix.Bits())
		} else {
			b := a.As16()
			copy(val[off:], b[:])
			val[off+16] = byte(fec.Prefix.Bits())
		}
	case FECTypeRSVPv4LSP:
		ep := fec.TunnelEndpoint.As4()
		copy(val[0:4], ep[:])
		binary.BigEndian.PutUint16(val[6:8], fec.TunnelID)
		ext := fec.ExtendedTunnelID.As4()
		copy(val[8:12], ext[:])
		s := fec.SenderAddress.As4()
		copy(val[12:16], s[:])
		binary.BigEndian.PutUint16(val[18:20], fec.LSPID)
	case FECTypeRSVPv6LSP:
		ep := fec.TunnelEndpoint.As16()
		copy(val[0:16], ep[:])
		binary.BigEndian.PutUint16(val[18:20], fec.TunnelID)
		ext := fec.ExtendedTunnelID.As16()
		copy(val[20:36], ext[:])
		s := fec.SenderAddress.As16()
		copy(val[36:52], s[:])
		binary.BigEndian.PutUint16(val[54:56], fec.LSPID)
	case FECTypeL2VPNEndpoint:
		binary.BigEndian.PutUint64(val[0:8], fec.RouteDistinguisher)
		binary.BigEndian.PutUint16(val[8:10], fec.SenderVEID)
		binary.BigEndian.PutUint16(val[10:12], fec.ReceiverVEID)
		binary.BigEndian.PutUint16(val[12:14], fec.Encapsulation)
	case FECTypeNil:
		binary.BigEndian.PutUint32(val[0:4], fec.Label)
	default:
		copy(val, fec.Raw)
	}
	return 4 + l + pad4(l), nil
}
