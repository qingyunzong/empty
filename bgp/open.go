package bgp

import "encoding/binary"

// OpenParameter is one OPEN Optional Parameter TLV.
type OpenParameter struct {
	Type  uint8
	Value []byte
}

// Capability is one BGP Capabilities TLV (RFC 5492).
type Capability struct {
	Code  uint8
	Value []byte
}

// MPCapability is the decoded value of Capability Code 1.
type MPCapability struct {
	AFI  uint16
	SAFI uint8
}

// Encode returns the four-octet MP capability value.
func (m MPCapability) Encode() []byte {
	out := make([]byte, 4)
	binary.BigEndian.PutUint16(out[0:2], m.AFI)
	out[2] = 0 // Reserved
	out[3] = m.SAFI
	return out
}

// DecodeMPCapability decodes an MP-BGP capability value.
func DecodeMPCapability(c Capability) (MPCapability, bool) {
	if c.Code != CapMultiprotocol || len(c.Value) != 4 {
		return MPCapability{}, false
	}
	return MPCapability{
		AFI:  binary.BigEndian.Uint16(c.Value[0:2]),
		SAFI: c.Value[3],
	}, true
}

// OpenMessage is a decoded BGP OPEN.
type OpenMessage struct {
	Version      uint8
	MyAS         uint16
	HoldTime     uint16
	RouterID     [4]byte
	Parameters   []OpenParameter
	Capabilities []Capability
	// FourOctetASN is populated from Capability Code 65.
	FourOctetASN uint32
}

// NewOpen builds a conventional OPEN.  ASNs above 65535 use ASTrans in the
// two-octet My AS field and an RFC 6793 four-octet ASN capability.
func NewOpen(asn uint32, routerID [4]byte, holdTime uint16, caps ...Capability) *OpenMessage {
	o := &OpenMessage{
		Version:  4,
		HoldTime: holdTime,
		RouterID: routerID,
	}
	if asn > 0xffff {
		o.MyAS = ASTrans
		o.FourOctetASN = asn
		o.Capabilities = append(o.Capabilities, Capability{
			Code:  CapFourOctetASN,
			Value: binary.BigEndian.AppendUint32(nil, asn),
		})
	} else {
		o.MyAS = uint16(asn)
	}
	o.Capabilities = append(o.Capabilities, caps...)
	return o
}

// AddMPCapability appends an MP-BGP capability.
func (o *OpenMessage) AddMPCapability(afi uint16, safi uint8) {
	o.Capabilities = append(o.Capabilities, Capability{
		Code:  CapMultiprotocol,
		Value: MPCapability{AFI: afi, SAFI: safi}.Encode(),
	})
}

// EnableFourOctetASN adds or replaces the RFC 6793 AS4 capability.
func (o *OpenMessage) EnableFourOctetASN(asn uint32) {
	o.FourOctetASN = asn
	if asn > 0xffff {
		o.MyAS = ASTrans
	}
	for i := range o.Capabilities {
		if o.Capabilities[i].Code == CapFourOctetASN {
			o.Capabilities[i].Value = binary.BigEndian.AppendUint32(nil, asn)
			return
		}
	}
	o.Capabilities = append(o.Capabilities, Capability{
		Code:  CapFourOctetASN,
		Value: binary.BigEndian.AppendUint32(nil, asn),
	})
}

// AS4Supported reports whether a valid four-octet ASN capability is present.
func (o *OpenMessage) AS4Supported() bool {
	if o == nil {
		return false
	}
	if o.FourOctetASN != 0 {
		return true
	}
	for _, c := range o.Capabilities {
		if c.Code == CapFourOctetASN && len(c.Value) == 4 {
			return true
		}
	}
	return false
}

// LogicalASN returns the negotiated four-octet ASN when available, otherwise
// the two-octet OPEN My AS value.
func (o *OpenMessage) LogicalASN() uint32 {
	if o == nil {
		return 0
	}
	if o.FourOctetASN != 0 {
		return o.FourOctetASN
	}
	for _, c := range o.Capabilities {
		if c.Code == CapFourOctetASN && len(c.Value) == 4 {
			return binary.BigEndian.Uint32(c.Value)
		}
	}
	return uint32(o.MyAS)
}

// MPCapabilities returns all decodable MP-BGP capabilities.
func (o *OpenMessage) MPCapabilities() []MPCapability {
	var result []MPCapability
	for _, c := range o.Capabilities {
		if mp, ok := DecodeMPCapability(c); ok {
			result = append(result, mp)
		}
	}
	return result
}

func decodeOpen(data []byte) (*OpenMessage, *BGPError) {
	o := &OpenMessage{Version: data[HeaderSize]}
	if o.Version != 4 {
		return o, openError(OpenSubcodeUnsupportedVersion,
			"unsupported BGP OPEN version")
	}

	o.MyAS = binary.BigEndian.Uint16(data[20:22])
	o.HoldTime = binary.BigEndian.Uint16(data[22:24])
	copy(o.RouterID[:], data[24:28])

	optionalLength := int(data[28])
	paramsStart := HeaderSize + 10 // version, AS, hold, ID, opt-length
	paramsEnd := paramsStart + optionalLength
	if paramsEnd > len(data) || paramsEnd < paramsStart {
		return o, openError(OpenSubcodeUnspecific,
			"OPEN Optional Parameter Length exceeds message")
	}
	if paramsEnd != len(data) {
		return o, openError(OpenSubcodeUnspecific,
			"OPEN Optional Parameter Length does not match message length")
	}
	params := data[paramsStart:paramsEnd]

	for pos := 0; pos < len(params); {
		if len(params)-pos < 2 {
			return o, openError(OpenSubcodeUnspecific, "truncated OPEN parameter header")
		}
		parameterType := params[pos]
		parameterLength := int(params[pos+1])
		pos += 2
		if pos+parameterLength > len(params) {
			return o, openError(OpenSubcodeUnspecific, "OPEN parameter value overruns Optional Parameters")
		}
		value := params[pos : pos+parameterLength]
		pos += parameterLength
		o.Parameters = append(o.Parameters, OpenParameter{Type: parameterType, Value: value})

		if parameterType == 2 { // Capabilities parameter (RFC 5492)
			caps, asn, err := decodeCapabilities(value)
			if err != nil {
				return o, err
			}
			o.Capabilities = append(o.Capabilities, caps...)
			if asn != 0 {
				o.FourOctetASN = asn
			}
		}
	}

	if o.MyAS == 0 && o.FourOctetASN == 0 {
		return o, openError(OpenSubcodeBadPeerAS, "OPEN My AS is zero")
	}
	if o.RouterID == [4]byte{} {
		return o, openError(OpenSubcodeBadBGPIdentifier, "OPEN BGP Identifier is zero")
	}
	if o.HoldTime != 0 && o.HoldTime < 3 {
		return o, openError(OpenSubcodeUnacceptableHoldTime, "Hold Time is below three seconds")
	}
	return o, nil
}

func decodeCapabilities(value []byte) ([]Capability, uint32, *BGPError) {
	caps := make([]Capability, 0, 4)
	var asn uint32
	for pos := 0; pos < len(value); {
		if len(value)-pos < 2 {
			return caps, asn, openError(OpenSubcodeUnspecific, "truncated Capability TLV header")
		}
		code := value[pos]
		length := int(value[pos+1])
		pos += 2
		if pos+length > len(value) {
			return caps, asn, openError(OpenSubcodeUnspecific, "Capability value overruns Capabilities parameter")
		}
		capValue := value[pos : pos+length]
		pos += length
		caps = append(caps, Capability{Code: code, Value: capValue})

		if code == CapFourOctetASN {
			if length != 4 {
				return caps, asn, openError(OpenSubcodeUnspecific,
					"four-octet ASN capability value must be four octets")
			}
			asn = binary.BigEndian.Uint32(capValue)
		}
		if code == CapMultiprotocol && length != 4 {
			return caps, asn, openError(OpenSubcodeUnspecific,
				"MP-BGP capability value must be four octets")
		}
	}
	return caps, asn, nil
}
