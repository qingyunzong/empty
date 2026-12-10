package twamp

import "encoding/binary"

// Message is implemented by every TWAMP-Control message supported by the
// package.  Messages are fixed-size on the wire and can be encoded back to
// their exact RFC 5357 byte layout.
type Message interface {
	// Kind returns the message kind.
	Kind() Kind
	// Size returns the fixed wire size in octets.
	Size() int
	// MarshalBinary returns the exact wire encoding.
	MarshalBinary() ([]byte, error)
	// AppendEncode appends the exact wire encoding to dst and returns the
	// extended slice.  It never returns an error for a well-formed struct.
	AppendEncode(dst []byte) []byte
}

// appendUint16 appends a big-endian uint16.
func appendUint16(dst []byte, v uint16) []byte {
	var buf [2]byte
	binary.BigEndian.PutUint16(buf[:], v)
	return append(dst, buf[:]...)
}

// appendUint32 appends a big-endian uint32.
func appendUint32(dst []byte, v uint32) []byte {
	var buf [4]byte
	binary.BigEndian.PutUint32(buf[:], v)
	return append(dst, buf[:]...)
}

// appendBytes appends a fixed array/slice region.
func appendBytes(dst, src []byte) []byte { return append(dst, src...) }

// allZero reports whether every byte of b is zero.
func allZero(b []byte) bool {
	for _, v := range b {
		if v != 0 {
			return false
		}
	}
	return true
}

// checkExactLength verifies that b has the expected fixed size.
func checkExactLength(b []byte, size int, kind Kind) error {
	if len(b) != size {
		return &ProtocolError{
			Kind:   ErrLength,
			Type:   kind,
			Field:  "length",
			Detail: "expected " + itoa(size) + " octets, got " + itoa(len(b)),
		}
	}
	return nil
}

func itoa(v int) string {
	if v == 0 {
		return "0"
	}
	var buf [20]byte
	i := len(buf)
	for v > 0 {
		i--
		buf[i] = byte('0' + v%10)
		v /= 10
	}
	return string(buf[i:])
}

// ServerGreeting is the first message sent by the TWAMP Server immediately
// after the TCP connection is accepted (RFC 5357 §3.1).
type ServerGreeting struct {
	// Unused is the leading 12-octet reserved region; strict decoding
	// requires it to be all zero.
	Unused [12]byte
	// Mode is the bit-wise OR of core modes the server supports.
	Mode Mode
	// Challenge is the 16-octet server random challenge used in key
	// derivation for authenticated/encrypted modes.
	Challenge [16]byte
	// Salt is the 16-octet PBKDF2 salt.
	Salt [16]byte
	// Count is the PBKDF2 iteration count (a power of two per RFC 4656).
	Count uint32
	// MBZ is the trailing 4-octet must-be-zero region.
	MBZ uint32
}

// Kind implements Message.
func (*ServerGreeting) Kind() Kind { return KindServerGreeting }

// Size implements Message.
func (*ServerGreeting) Size() int { return ServerGreetingSize }

// MarshalBinary implements encoding.BinaryMarshaler.
func (g *ServerGreeting) MarshalBinary() ([]byte, error) {
	return g.AppendEncode(nil), nil
}

// AppendEncode implements Message.
func (g *ServerGreeting) AppendEncode(dst []byte) []byte {
	dst = appendBytes(dst, g.Unused[:])
	dst = appendUint32(dst, uint32(g.Mode))
	dst = appendBytes(dst, g.Challenge[:])
	dst = appendBytes(dst, g.Salt[:])
	dst = appendUint32(dst, g.Count)
	dst = appendUint32(dst, g.MBZ)
	return dst
}

// Validate applies the strict RFC 5357 conformance rules.
func (g *ServerGreeting) Validate() error {
	if !allZero(g.Unused[:]) {
		return frameError(ErrReserved, "server-greeting.unused", "leading 12-octet reserved region is non-zero")
	}
	if !g.Mode.ValidGreeting() {
		return frameError(ErrMode, "server-greeting.mode", "greeting must advertise a non-empty subset of modes 1/2/4 without reserved bits: "+g.Mode.String())
	}
	if g.MBZ != 0 {
		return frameError(ErrReserved, "server-greeting.mbz", "trailing MBZ field is non-zero")
	}
	return nil
}

// ParseServerGreeting decodes and strictly validates a exactly
// ServerGreetingSize-byte Server Greeting frame.
func ParseServerGreeting(b []byte) (*ServerGreeting, error) {
	if err := checkExactLength(b, ServerGreetingSize, KindServerGreeting); err != nil {
		return nil, err
	}
	g := &ServerGreeting{}
	copy(g.Unused[:], b[0:12])
	g.Mode = Mode(binary.BigEndian.Uint32(b[12:16]))
	copy(g.Challenge[:], b[16:32])
	copy(g.Salt[:], b[32:48])
	g.Count = binary.BigEndian.Uint32(b[48:52])
	g.MBZ = binary.BigEndian.Uint32(b[52:56])
	if err := g.Validate(); err != nil {
		return nil, err
	}
	return g, nil
}

// NewServerGreeting builds a strict-conformant greeting with all reserved
// regions zero.  mode must be a non-empty subset of the core modes.
func NewServerGreeting(mode Mode, challenge, salt []byte, count uint32) (*ServerGreeting, error) {
	g := &ServerGreeting{Mode: mode, Count: count}
	if len(challenge) != 0 {
		if len(challenge) != 16 {
			return nil, frameError(ErrLength, "server-greeting.challenge", "challenge must be 16 octets")
		}
		copy(g.Challenge[:], challenge)
	}
	if len(salt) != 0 {
		if len(salt) != 16 {
			return nil, frameError(ErrLength, "server-greeting.salt", "salt must be 16 octets")
		}
		copy(g.Salt[:], salt)
	}
	if err := g.Validate(); err != nil {
		return nil, err
	}
	return g, nil
}

// ClientResponse is the Set-Up-Response sent by the Control-Client in reply
// to a Server Greeting (RFC 4656 §3.2).  In unauthenticated mode KeyID,
// Token and ClientIV are unused and should be zero; the fixed layout is
// identical in every mode.
type ClientResponse struct {
	// Unused is the leading 12-octet reserved region (must be zero).
	Unused [12]byte
	// Mode is the exactly-one selected core mode.
	Mode Mode
	// KeyID is the 80-octet zero-padded UTF-8 key identifier.
	KeyID [80]byte
	// Token is the 64-octet encrypted authentication token.
	Token [64]byte
	// ClientIV is the 16-octet client initialization vector.
	ClientIV [16]byte
}

// Kind implements Message.
func (*ClientResponse) Kind() Kind { return KindClientResponse }

// Size implements Message.
func (*ClientResponse) Size() int { return ClientResponseSize }

// MarshalBinary implements encoding.BinaryMarshaler.
func (c *ClientResponse) MarshalBinary() ([]byte, error) {
	return c.AppendEncode(nil), nil
}

// AppendEncode implements Message.
func (c *ClientResponse) AppendEncode(dst []byte) []byte {
	dst = appendBytes(dst, c.Unused[:])
	dst = appendUint32(dst, uint32(c.Mode))
	dst = appendBytes(dst, c.KeyID[:])
	dst = appendBytes(dst, c.Token[:])
	dst = appendBytes(dst, c.ClientIV[:])
	return dst
}

// KeyIDString returns the KeyID as a trimmed UTF-8 string (zero padding
// removed).
func (c *ClientResponse) KeyIDString() string {
	end := 0
	for end < len(c.KeyID) && c.KeyID[end] != 0 {
		end++
	}
	return string(c.KeyID[:end])
}

// SetKeyID stores a UTF-8 key identifier, zero-padding the fixed 80-octet
// field.  It returns ErrLength if id is longer than 80 bytes.
func (c *ClientResponse) SetKeyID(id string) error {
	if len(id) > len(c.KeyID) {
		return frameError(ErrLength, "client-response.keyid", "KeyID exceeds 80 octets")
	}
	clear(c.KeyID[:])
	copy(c.KeyID[:], id)
	return nil
}

// Validate applies the strict conformance rules.
func (c *ClientResponse) Validate() error {
	if !allZero(c.Unused[:]) {
		return frameError(ErrReserved, "client-response.unused", "leading 12-octet reserved region is non-zero")
	}
	if !c.Mode.ValidSelection() {
		return frameError(ErrMode, "client-response.mode", "client response must select exactly one of modes 1/2/4: "+c.Mode.String())
	}
	return nil
}

// ParseClientResponse decodes and strictly validates a
// ClientResponseSize-byte Client Response frame.
func ParseClientResponse(b []byte) (*ClientResponse, error) {
	if err := checkExactLength(b, ClientResponseSize, KindClientResponse); err != nil {
		return nil, err
	}
	c := &ClientResponse{}
	copy(c.Unused[:], b[0:12])
	c.Mode = Mode(binary.BigEndian.Uint32(b[12:16]))
	copy(c.KeyID[:], b[16:96])
	copy(c.Token[:], b[96:160])
	copy(c.ClientIV[:], b[160:176])
	if err := c.Validate(); err != nil {
		return nil, err
	}
	return c, nil
}

// NewClientResponse builds a strict-conformant Client Response selecting mode.
// The crypto material slices (keyID may be a string via SetKeyID) are copied
// into the fixed fields; nil/short slices are zero padded.
func NewClientResponse(mode Mode, keyID, token, clientIV []byte) (*ClientResponse, error) {
	c := &ClientResponse{Mode: mode}
	if len(keyID) > len(c.KeyID) || len(token) > len(c.Token) || len(clientIV) > len(c.ClientIV) {
		return nil, frameError(ErrLength, "client-response", "crypto field exceeds its fixed size")
	}
	copy(c.KeyID[:], keyID)
	copy(c.Token[:], token)
	copy(c.ClientIV[:], clientIV)
	if err := c.Validate(); err != nil {
		return nil, err
	}
	return c, nil
}
