package bgp

import (
	"encoding/binary"
	"fmt"
)

// Open is a BGP OPEN message.
type Open struct {
	Version  uint8
	AS       uint16
	HoldTime uint16
	RouterID [4]byte
	Params   []OpenParam
}

func (Open) Type() Type { return OpenMsg }

// OpenParam is an OPEN optional parameter. Capability parameters
// (Type 2) can be expanded with Capabilities().
type OpenParam struct {
	Type  uint8
	Value []byte
}

// Capability is a BGP capability (RFC 5492).
type Capability struct {
	Code  uint8
	Value []byte
}

// Capabilities decodes the parameter value as a capability list.
func (p OpenParam) Capabilities() ([]Capability, error) {
	c := &cursor{b: p.Value}
	var caps []Capability
	for !c.empty() {
		code := c.u8()
		v := c.take(int(c.u8()))
		if c.err != nil {
			return nil, fmt.Errorf("%w: capability list", ErrTruncated)
		}
		caps = append(caps, Capability{Code: code, Value: append([]byte(nil), v...)})
	}
	return caps, nil
}

func unmarshalOpen(body []byte) (Message, error) {
	c := &cursor{b: body}
	o := Open{
		Version:  c.u8(),
		AS:       c.u16(),
		HoldTime: c.u16(),
	}
	id := c.take(4)
	if c.err != nil {
		return nil, fmt.Errorf("%w: OPEN fixed header is 10 bytes, have %d", ErrTruncated, len(body))
	}
	copy(o.RouterID[:], id)
	params := c.take(int(c.u8()))
	if c.err != nil {
		return nil, fmt.Errorf("%w: OPEN optional-parameter length exceeds message of %d bytes",
			ErrLength, len(body))
	}
	pc := &cursor{b: params}
	for !pc.empty() {
		ptype := pc.u8()
		val := pc.take(int(pc.u8()))
		if pc.err != nil {
			return nil, fmt.Errorf("%w: OPEN optional parameter type %d", ErrTruncated, ptype)
		}
		o.Params = append(o.Params, OpenParam{Type: ptype, Value: append([]byte(nil), val...)})
	}
	return o, nil
}

func (o Open) marshalBody() ([]byte, error) {
	out := make([]byte, 0, 29)
	out = append(out, o.Version)
	out = binary.BigEndian.AppendUint16(out, o.AS)
	out = binary.BigEndian.AppendUint16(out, o.HoldTime)
	out = append(out, o.RouterID[:]...)
	var params []byte
	for _, p := range o.Params {
		if len(p.Value) > 255 {
			return nil, fmt.Errorf("%w: OPEN parameter type %d of %d bytes", ErrTooLarge, p.Type, len(p.Value))
		}
		params = append(params, p.Type, byte(len(p.Value)))
		params = append(params, p.Value...)
	}
	if len(params) > 255 {
		return nil, fmt.Errorf("%w: OPEN parameters of %d bytes", ErrTooLarge, len(params))
	}
	out = append(out, byte(len(params)))
	return append(out, params...), nil
}
