package twamp

// ServerStart is the Server-Start message that completes control-connection
// setup after the Client Response (RFC 4656 §3.3; TWAMP follows the OWAMP
// setup procedure per RFC 5357 §3.1).  Its unusual fixed layout places the
// one-octet Accept code after a 15-octet MBZ region, followed by the
// server-generated Server-IV, the server start timestamp and a trailing MBZ
// region.  The message has no HMAC; the first Accept-Session HMAC also covers
// it (RFC 5357 §3.2).
type ServerStart struct {
	// MBZPrefix is the 15-octet must-be-zero region preceding Accept.
	MBZPrefix [15]byte
	// Accept is the setup acceptance code (0 means setup accepted).
	Accept AcceptCode
	// ServerIV is the 16-octet server initialization vector.
	ServerIV [16]byte
	// StartTime is the timestamp of the server process instantiation.
	StartTime Timestamp
	// MBZSuffix is the trailing 8-octet must-be-zero region.
	MBZSuffix [8]byte
}

// Kind implements Message.
func (*ServerStart) Kind() Kind { return KindServerStart }

// Size implements Message.
func (*ServerStart) Size() int { return ServerStartSize }

// MarshalBinary implements encoding.BinaryMarshaler.
func (s *ServerStart) MarshalBinary() ([]byte, error) {
	return s.AppendEncode(nil), nil
}

// AppendEncode implements Message.
func (s *ServerStart) AppendEncode(dst []byte) []byte {
	dst = appendBytes(dst, s.MBZPrefix[:])
	dst = append(dst, byte(s.Accept))
	dst = appendBytes(dst, s.ServerIV[:])
	dst = s.StartTime.AppendEncode(dst)
	dst = appendBytes(dst, s.MBZSuffix[:])
	return dst
}

// Validate applies the strict conformance rules.  A non-zero Accept code is
// a legal protocol rejection (the connection should be closed after the
// message); only codes outside 0..5 are treated as abnormal status codes.
func (s *ServerStart) Validate() error {
	if !allZero(s.MBZPrefix[:]) {
		return frameError(ErrReserved, "server-start.mbz-prefix", "15-octet reserved prefix is non-zero")
	}
	if !s.Accept.Valid() {
		return frameError(ErrAccept, "server-start.accept", "abnormal setup accept code "+s.Accept.String())
	}
	if !allZero(s.MBZSuffix[:]) {
		return frameError(ErrReserved, "server-start.mbz-suffix", "trailing 8-octet reserved region is non-zero")
	}
	return nil
}

// ParseServerStart decodes and strictly validates a ServerStartSize-byte
// Server-Start frame.
func ParseServerStart(b []byte) (*ServerStart, error) {
	if err := checkExactLength(b, ServerStartSize, KindServerStart); err != nil {
		return nil, err
	}
	s := &ServerStart{
		Accept:    AcceptCode(b[15]),
		StartTime: DecodeTimestamp(b[32:40]),
	}
	copy(s.MBZPrefix[:], b[0:15])
	copy(s.ServerIV[:], b[16:32])
	copy(s.MBZSuffix[:], b[40:48])
	if err := s.Validate(); err != nil {
		return nil, err
	}
	return s, nil
}

// NewServerStart builds a strict-conformant Server-Start message.  When
// accept is AcceptOK the reserved regions are zero; serverIV may be nil (zero
// padded).
func NewServerStart(accept AcceptCode, serverIV []byte, startTime Timestamp) (*ServerStart, error) {
	s := &ServerStart{Accept: accept, StartTime: startTime}
	if len(serverIV) > len(s.ServerIV) {
		return nil, frameError(ErrLength, "server-start.server-iv", "ServerIV must be 16 octets")
	}
	copy(s.ServerIV[:], serverIV)
	if err := s.Validate(); err != nil {
		return nil, err
	}
	return s, nil
}
