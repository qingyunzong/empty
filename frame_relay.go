package framecodec

import "fmt"

// Q922Address is the parsed Q.922 Frame Relay address.
type Q922Address struct {
	Bytes  []byte
	Length int
	DLCI   uint16
}

// SNAPHeader is the five-octet SNAP header used when the Frame Relay NLPID is
// zero.
type SNAPHeader struct {
	OUI [3]byte
	PID uint16
}

// FrameRelayFrame is a decoded RFC 2427/2684 Frame Relay frame.
type FrameRelayFrame struct {
	Address       Q922Address
	Control       []byte
	ControlLength int
	NLPID         byte
	SNAP          SNAPHeader
	HasSNAP       bool
	Payload       []byte
	HeaderLength  int
}

// ParseQ922Address reads at most four Q.922 address octets and requires an
// EA=1 terminator in octet two, three, or four.
func ParseQ922Address(packet []byte) (Q922Address, int, error) {
	if len(packet) == 0 {
		return Q922Address{}, 0, fmt.Errorf("%w: missing Q.922 address", ErrTruncated)
	}

	for octets := 1; octets <= 4; octets++ {
		if octets > len(packet) {
			return Q922Address{}, 0, fmt.Errorf("%w: Q.922 address has no EA=1 terminator", ErrTruncated)
		}
		if packet[octets-1]&0x01 == 0 {
			continue
		}
		if octets < 2 {
			return Q922Address{}, 0, fmt.Errorf("%w: got %d", ErrAddressTooShort, octets)
		}
		address := Q922Address{
			Bytes:  packet[:octets],
			Length: octets,
			DLCI:   uint16(packet[0]>>2)<<4 | uint16(packet[1]>>4),
		}
		return address, octets, nil
	}

	return Q922Address{}, 0, fmt.Errorf("%w: examined 4 octets", ErrAddressTooLong)
}

// DecodeFrameRelay decodes one complete RFC 2427/2684 Frame Relay frame.
// Payload begins after the NLPID, or after the optional five-octet SNAP header.
func DecodeFrameRelay(packet []byte) (FrameRelayFrame, error) {
	if len(packet) > MaxPacketSize {
		return FrameRelayFrame{}, fmt.Errorf("%w: got %d octets", ErrPacketTooLarge, len(packet))
	}

	address, offset, err := ParseQ922Address(packet)
	if err != nil {
		return FrameRelayFrame{}, err
	}
	if offset >= len(packet) {
		return FrameRelayFrame{}, fmt.Errorf("%w: missing Frame Relay control field", ErrTruncated)
	}

	controlLength := 1
	if packet[offset]&0x01 == 0 {
		controlLength = 2
	}
	if offset+controlLength > len(packet) {
		return FrameRelayFrame{}, fmt.Errorf("%w: missing second control octet", ErrTruncated)
	}
	control := packet[offset : offset+controlLength]
	offset += controlLength

	if controlLength == 1 {
		if offset >= len(packet) {
			return FrameRelayFrame{}, fmt.Errorf("%w: missing Frame Relay pad field", ErrTruncated)
		}
		if packet[offset] != 0 {
			return FrameRelayFrame{}, fmt.Errorf("%w: got 0x%02x", ErrBadPad, packet[offset])
		}
		offset++
	}

	if offset >= len(packet) {
		return FrameRelayFrame{}, fmt.Errorf("%w: missing NLPID", ErrTruncated)
	}
	npid := packet[offset]
	offset++

	var snap SNAPHeader
	hasSNAP := npid == 0
	if hasSNAP {
		if len(packet)-offset < 5 {
			return FrameRelayFrame{}, fmt.Errorf("%w: need 5 octets, have %d", ErrBadSNAP, len(packet)-offset)
		}
		snap.OUI = [3]byte{packet[offset], packet[offset+1], packet[offset+2]}
		snap.PID = uint16(packet[offset+3])<<8 | uint16(packet[offset+4])
		offset += 5
	}

	return FrameRelayFrame{
		Address:       address,
		Control:       control,
		ControlLength: controlLength,
		NLPID:         npid,
		SNAP:          snap,
		HasSNAP:       hasSNAP,
		Payload:       packet[offset:],
		HeaderLength:  offset,
	}, nil
}

// EncodeQ922Address builds a syntactically valid two-, three-, or four-octet
// Q.922 address with EA=1 only in the final octet.
func EncodeQ922Address(dlci uint16, length int) ([]byte, error) {
	if dlci > 0x03FF {
		return nil, fmt.Errorf("%w: got %d", ErrInvalidDLCI, dlci)
	}
	if length < 2 || length > 4 {
		return nil, fmt.Errorf("%w: got %d", ErrInvalidAddress, length)
	}

	address := make([]byte, length)
	address[0] = byte((dlci>>4)&0x3F) << 2
	address[1] = byte(dlci&0x0F) << 4
	if length == 2 {
		address[1] |= 0x01
	} else {
		for i := 1; i < length-1; i++ {
			address[i] &^= 0x01
		}
		address[length-1] = 0x01
	}
	return address, nil
}

// EncodeFrameRelay builds a UI frame with a two-octet Q.922 address, a
// one-octet control field, zero pad, and the supplied NLPID.
func EncodeFrameRelay(dlci uint16, npid byte, payload []byte) ([]byte, error) {
	return encodeFrameRelay(dlci, npid, nil, payload)
}

// EncodeFrameRelaySNAP builds a UI frame with NLPID zero followed by a SNAP
// header.
func EncodeFrameRelaySNAP(dlci uint16, oui [3]byte, pid uint16, payload []byte) ([]byte, error) {
	snap := []byte{oui[0], oui[1], oui[2], byte(pid >> 8), byte(pid)}
	return encodeFrameRelay(dlci, 0, snap, payload)
}

func encodeFrameRelay(dlci uint16, npid byte, headerTail, payload []byte) ([]byte, error) {
	fixedLength := 2 + 1 + 1 + 1 + len(headerTail)
	if fixedLength > MaxPacketSize-len(payload) {
		return nil, fmt.Errorf("%w: encoded length exceeds limit", ErrPacketTooLarge)
	}

	address, err := EncodeQ922Address(dlci, 2)
	if err != nil {
		return nil, err
	}

	frame := make([]byte, 0, fixedLength+len(payload))
	frame = append(frame, address...)
	frame = append(frame, 0x03, 0x00, npid)
	frame = append(frame, headerTail...)
	frame = append(frame, payload...)
	return frame, nil
}
