package bgp

import (
	"encoding/binary"
	"io"
)

func mustEncode(message *Message) []byte {
	wire, err := message.Encode()
	if err != nil {
		panic(err)
	}
	return wire
}

func testOpenWire() []byte {
	open := NewOpen(650000, [4]byte{10, 0, 0, 1}, 90)
	open.AddMPCapability(AFIIPv6, SAFIUnicast)
	return mustEncode(&Message{Type: TypeOpen, Open: open})
}

func testUpdateWire() []byte {
	update := &UpdateMessage{
		WithdrawnRoutes: []Prefix{{AFI: AFIIPv4, Bits: 32, Bytes: []byte{10, 0, 0, 9}}},
		HasOrigin:       true,
		Origin:          0,
		ASPath: &ASPath{Width: 4, Segments: []ASPathSegment{
			{Type: 2, ASNs: []uint32{650000, 650001}},
		}},
		NextHop:      []byte{192, 168, 1, 1},
		HasMED:       true,
		MED:          100,
		HasLocalPref: true,
		LocalPref:    200,
		Communities:  []uint32{uint32(65001)<<16 | 100},
		NLRI: []Prefix{
			{AFI: AFIIPv4, Bits: 24, Bytes: []byte{10, 0, 0}},
			{AFI: AFIIPv4, Bits: 32, Bytes: []byte{10, 0, 0, 1}},
		},
	}
	return mustEncode(&Message{Type: TypeUpdate, Update: update})
}

func testMPReachWire() []byte {
	mp := &MPNLRI{
		AFI:           AFIIPv6,
		SAFI:          SAFIUnicast,
		NextHopLength: 16,
		NextHop:       []byte{0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1},
		NLRI: []Prefix{
			{AFI: AFIIPv6, Bits: 64, Bytes: []byte{0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0}},
			{AFI: AFIIPv6, Bits: 128, Bytes: []byte{
				0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1,
			}},
		},
	}
	value, err := appendMPReachValue(nil, mp)
	if err != nil {
		panic(err)
	}
	attr, err := appendAttributeTLV(nil, AttrFlagOptional|AttrFlagTransitive, AttrMPReachNLRI, value)
	if err != nil {
		panic(err)
	}
	return rawUpdate(nil, attr, nil)
}

func testMPUnreachWire() []byte {
	mp := &MPNLRI{
		AFI:  AFIIPv4,
		SAFI: SAFIUnicast,
		Withdrawn: []Prefix{
			{AFI: AFIIPv4, Bits: 24, Bytes: []byte{192, 168, 1}},
		},
	}
	value, err := appendMPUnreachValue(nil, mp)
	if err != nil {
		panic(err)
	}
	attr, err := appendAttributeTLV(nil, AttrFlagOptional|AttrFlagTransitive, AttrMPUnreachNLRI, value)
	if err != nil {
		panic(err)
	}
	return rawUpdate(nil, attr, nil)
}

func rawUpdate(withdrawn, attributeBlock, nlri []byte) []byte {
	wire := appendHeader(nil, TypeUpdate, 0)
	wire = binary.BigEndian.AppendUint16(wire, uint16(len(withdrawn)))
	wire = append(wire, withdrawn...)
	wire = binary.BigEndian.AppendUint16(wire, uint16(len(attributeBlock)))
	wire = append(wire, attributeBlock...)
	wire = append(wire, nlri...)
	binary.BigEndian.PutUint16(wire[16:18], uint16(len(wire)))
	return wire
}

func tlv(flags, attributeType uint8, value []byte) []byte {
	wire, err := appendAttributeTLV(nil, flags, attributeType, value)
	if err != nil {
		panic(err)
	}
	return wire
}

type chunkReader struct {
	data []byte
	pos  int
	size int
}

func (r *chunkReader) Read(p []byte) (int, error) {
	if r.pos >= len(r.data) {
		return 0, io.EOF
	}
	n := len(p)
	if n > r.size {
		n = r.size
	}
	if remaining := len(r.data) - r.pos; n > remaining {
		n = remaining
	}
	copy(p, r.data[r.pos:r.pos+n])
	r.pos += n
	return n, nil
}

type repeatReader struct {
	data []byte
	pos  int
}

func (r *repeatReader) Read(p []byte) (int, error) {
	if len(p) == 0 {
		return 0, nil
	}
	if r.pos >= len(r.data) {
		r.pos = 0
	}
	n := copy(p, r.data[r.pos:])
	r.pos += n
	return n, nil
}
