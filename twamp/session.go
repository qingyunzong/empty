package twamp

import "encoding/binary"

// IP version values carried by the IPVN field of Request-TW-Session.
const (
	IPVersion4 byte = 4
	IPVersion6 byte = 6
)

// RequestSession is the Request-TW-Session command (Command Number 5) sent by
// the Control-Client (RFC 5357 §3.5).  It is the RFC 4656 §3.5
// Request-Session layout without Schedule Slot Descriptions and with a single
// HMAC.  In TWAMP Number-of-Schedule-Slots and Number-of-Packets MUST be
// zero, the request SID MUST be zero and Conf-Sender/Conf-Receiver MUST be
// zero because the reflector both sends and receives test packets.
type RequestSession struct {
	// Command is always CommandRequestTWSession (5) on the wire.
	Command byte
	// Reserved0 is the byte after the command number (must be zero).
	Reserved0 byte
	// IPVersion is the IP version used by both address blocks (4 or 6).
	IPVersion byte
	// ConfFlags packs Conf-Sender (bit 0) and Conf-Receiver (bit 1);
	// TWAMP requires both bits to be zero.
	ConfFlags byte
	// TypeP is the Type-P descriptor (DSCP/PHB) word.
	TypeP uint32
	// SID is the session identifier; the client MUST set it to zero.
	SID [16]byte
	// PaddingLength is the requested test-packet padding length in octets.
	PaddingLength uint32
	// StartTime is the session start timestamp (zero means start on Start).
	StartTime Timestamp
	// Timeout is the post-Stop reflection interval in TWAMP.
	Timeout Timestamp
	// NumberOfScheduleSlots must be zero in TWAMP.
	NumberOfScheduleSlots uint32
	// NumberOfPackets must be zero in TWAMP.
	NumberOfPackets uint32
	// SenderPort is the UDP port the Session-Sender uses.
	SenderPort uint16
	// ReceiverPort is the UDP port the Session-Reflector listens on.
	ReceiverPort uint16
	// SenderAddress is the fixed 16-octet address block; for IPv4 the
	// first four octets hold the address and the remaining 12 are MBZ.
	SenderAddress [16]byte
	// ReceiverAddress is the fixed 16-octet address block.
	ReceiverAddress [16]byte
	// ReservedTail is the 8-octet MBZ region before HMAC.
	ReservedTail [8]byte
	// HMAC is the 16-octet truncated HMAC-SHA1 authenticator (opaque to
	// this codec; zero in unauthenticated mode).
	HMAC [16]byte
}

// Kind implements Message.
func (*RequestSession) Kind() Kind { return KindRequestSession }

// Size implements Message.
func (*RequestSession) Size() int { return RequestSessionSize }

// MarshalBinary implements encoding.BinaryMarshaler.
func (r *RequestSession) MarshalBinary() ([]byte, error) {
	return r.AppendEncode(nil), nil
}

// AppendEncode implements Message.
func (r *RequestSession) AppendEncode(dst []byte) []byte {
	dst = append(dst, r.Command, r.Reserved0, r.IPVersion, r.ConfFlags)
	dst = appendUint32(dst, r.TypeP)
	dst = appendBytes(dst, r.SID[:])
	dst = appendUint32(dst, r.PaddingLength)
	dst = r.StartTime.AppendEncode(dst)
	dst = r.Timeout.AppendEncode(dst)
	dst = appendUint32(dst, r.NumberOfScheduleSlots)
	dst = appendUint32(dst, r.NumberOfPackets)
	dst = appendUint16(dst, r.SenderPort)
	dst = appendUint16(dst, r.ReceiverPort)
	dst = appendBytes(dst, r.SenderAddress[:])
	dst = appendBytes(dst, r.ReceiverAddress[:])
	dst = appendBytes(dst, r.ReservedTail[:])
	dst = appendBytes(dst, r.HMAC[:])
	return dst
}

// ConfSender reports the Conf-Sender flag.
func (r *RequestSession) ConfSender() bool { return r.ConfFlags&0x01 != 0 }

// ConfReceiver reports the Conf-Receiver flag.
func (r *RequestSession) ConfReceiver() bool { return r.ConfFlags&0x02 != 0 }

// SetConf sets the Conf-Sender/Conf-Receiver bits.
func (r *RequestSession) SetConf(sender, receiver bool) {
	r.ConfFlags = 0
	if sender {
		r.ConfFlags |= 0x01
	}
	if receiver {
		r.ConfFlags |= 0x02
	}
}

// Validate applies the strict RFC 5357 conformance rules.
func (r *RequestSession) Validate() error {
	if r.Command != CommandRequestTWSession {
		return frameError(ErrCommand, "request-session.command", "command number must be 5, got "+itoa(int(r.Command)))
	}
	if r.Reserved0 != 0 {
		return frameError(ErrReserved, "request-session.reserved0", "MBZ byte after command is non-zero")
	}
	if r.IPVersion != IPVersion4 && r.IPVersion != IPVersion6 {
		return frameError(ErrLength, "request-session.ipvn", "IPVN must be 4 or 6, got "+itoa(int(r.IPVersion)))
	}
	if r.ConfFlags&^0x03 != 0 {
		return frameError(ErrReserved, "request-session.conf-flags", "reserved flag bits are non-zero")
	}
	if r.ConfFlags != 0 {
		return frameError(ErrMode, "request-session.conf", "TWAMP requires Conf-Sender and Conf-Receiver to be zero")
	}
	if !allZero(r.SID[:]) {
		return frameError(ErrReserved, "request-session.sid", "request SID must be zero (server allocates the SID)")
	}
	if r.NumberOfScheduleSlots != 0 {
		return frameError(ErrLength, "request-session.number-of-schedule-slots", "TWAMP has no schedule slots and the field must be zero")
	}
	if r.NumberOfPackets != 0 {
		return frameError(ErrLength, "request-session.number-of-packets", "TWAMP does not use scheduled packet counts and the field must be zero")
	}
	if !allZero(r.ReservedTail[:]) {
		return frameError(ErrReserved, "request-session.reserved-tail", "8-octet MBZ region before HMAC is non-zero")
	}
	if r.IPVersion == IPVersion4 {
		if !allZero(r.SenderAddress[4:16]) {
			return frameError(ErrReserved, "request-session.sender-address", "IPv4 sender address block must be followed by 12 zero octets")
		}
		if !allZero(r.ReceiverAddress[4:16]) {
			return frameError(ErrReserved, "request-session.receiver-address", "IPv4 receiver address block must be followed by 12 zero octets")
		}
	}
	return nil
}

// ParseRequestSession decodes and strictly validates a RequestSessionSize
// Request-TW-Session frame.
func ParseRequestSession(b []byte) (*RequestSession, error) {
	if err := checkExactLength(b, RequestSessionSize, KindRequestSession); err != nil {
		return nil, err
	}
	r := &RequestSession{
		Command:               b[0],
		Reserved0:             b[1],
		IPVersion:             b[2],
		ConfFlags:             b[3],
		TypeP:                 binary.BigEndian.Uint32(b[4:8]),
		PaddingLength:         binary.BigEndian.Uint32(b[24:28]),
		StartTime:             DecodeTimestamp(b[28:36]),
		Timeout:               DecodeTimestamp(b[36:44]),
		NumberOfScheduleSlots: binary.BigEndian.Uint32(b[44:48]),
		NumberOfPackets:       binary.BigEndian.Uint32(b[48:52]),
		SenderPort:            binary.BigEndian.Uint16(b[52:54]),
		ReceiverPort:          binary.BigEndian.Uint16(b[54:56]),
	}
	copy(r.SID[:], b[8:24])
	copy(r.SenderAddress[:], b[56:72])
	copy(r.ReceiverAddress[:], b[72:88])
	copy(r.ReservedTail[:], b[88:96])
	copy(r.HMAC[:], b[96:112])
	if err := r.Validate(); err != nil {
		return nil, err
	}
	return r, nil
}

// NewRequestSession builds a strict-conformant Request-TW-Session with
// command 5 and all TWAMP-mandated zero fields.
func NewRequestSession(ipVersion byte, senderPort, receiverPort uint16, senderAddr, receiverAddr []byte, startTime, timeout Timestamp) (*RequestSession, error) {
	r := &RequestSession{
		Command:      CommandRequestTWSession,
		IPVersion:    ipVersion,
		StartTime:    startTime,
		Timeout:      timeout,
		SenderPort:   senderPort,
		ReceiverPort: receiverPort,
	}
	if len(senderAddr) > 16 || len(receiverAddr) > 16 {
		return nil, frameError(ErrLength, "request-session.address", "address block must be 16 octets")
	}
	copy(r.SenderAddress[:], senderAddr)
	copy(r.ReceiverAddress[:], receiverAddr)
	if err := r.Validate(); err != nil {
		return nil, err
	}
	return r, nil
}

// AcceptSession is the server response to a Request-TW-Session
// (RFC 4656 §3.6).  Accept=0 means the session is accepted and Port/SID are
// meaningful; non-zero codes are legal rejections and carry zeroed remaining
// fields per the spec.
type AcceptSession struct {
	// Accept is the session acceptance code (0..5 defined).
	Accept AcceptCode
	// MBZ is the one reserved byte after Accept (must be zero).
	MBZ byte
	// Port is the UDP port where the Session-Reflector receives packets.
	Port uint16
	// SID is the server-allocated session identifier.
	SID [16]byte
	// Reserved is the 12-octet MBZ region after SID.
	Reserved [12]byte
	// HMAC is the 16-octet authenticator.
	HMAC [16]byte
}

// Kind implements Message.
func (*AcceptSession) Kind() Kind { return KindAcceptSession }

// Size implements Message.
func (*AcceptSession) Size() int { return AcceptSessionSize }

// MarshalBinary implements encoding.BinaryMarshaler.
func (a *AcceptSession) MarshalBinary() ([]byte, error) {
	return a.AppendEncode(nil), nil
}

// AppendEncode implements Message.
func (a *AcceptSession) AppendEncode(dst []byte) []byte {
	dst = append(dst, byte(a.Accept), a.MBZ)
	dst = appendUint16(dst, a.Port)
	dst = appendBytes(dst, a.SID[:])
	dst = appendBytes(dst, a.Reserved[:])
	dst = appendBytes(dst, a.HMAC[:])
	return dst
}

// Validate applies the strict conformance rules.
func (a *AcceptSession) Validate() error {
	if !a.Accept.Valid() {
		return frameError(ErrAccept, "accept-session.accept", "abnormal session accept code "+a.Accept.String())
	}
	if a.MBZ != 0 {
		return frameError(ErrReserved, "accept-session.mbz", "reserved byte after Accept is non-zero")
	}
	if !allZero(a.Reserved[:]) {
		return frameError(ErrReserved, "accept-session.reserved", "12-octet MBZ region after SID is non-zero")
	}
	return nil
}

// ParseAcceptSession decodes and strictly validates an AcceptSessionSize
// Accept-Session frame.
func ParseAcceptSession(b []byte) (*AcceptSession, error) {
	if err := checkExactLength(b, AcceptSessionSize, KindAcceptSession); err != nil {
		return nil, err
	}
	a := &AcceptSession{
		Accept: AcceptCode(b[0]),
		MBZ:    b[1],
		Port:   binary.BigEndian.Uint16(b[2:4]),
	}
	copy(a.SID[:], b[4:20])
	copy(a.Reserved[:], b[20:32])
	copy(a.HMAC[:], b[32:48])
	if err := a.Validate(); err != nil {
		return nil, err
	}
	return a, nil
}

// NewAcceptSession builds a strict-conformant Accept-Session.  For an accepted
// session pass AcceptOK with the assigned port and SID; for a rejection pass
// a defined non-zero code (remaining fields may be zero).
func NewAcceptSession(accept AcceptCode, port uint16, sid, hmac []byte) (*AcceptSession, error) {
	a := &AcceptSession{Accept: accept, Port: port}
	if len(sid) > 16 || len(hmac) > 16 {
		return nil, frameError(ErrLength, "accept-session", "SID/HMAC exceed their fixed sizes")
	}
	copy(a.SID[:], sid)
	copy(a.HMAC[:], hmac)
	if err := a.Validate(); err != nil {
		return nil, err
	}
	return a, nil
}

// SessionControl is the common layout of Start-Sessions (command 2) and
// Stop-Sessions (command 3): Command(1) + MBZ[3] + NumberOfSessions(4) +
// MBZ[8] + HMAC[16], 32 octets total.
type SessionControl struct {
	// Command is CommandStartSessions (2) or CommandStopSessions (3).
	Command byte
	// Reserved is the 3-octet MBZ region after the command.
	Reserved [3]byte
	// NumberOfSessions is the number of sessions the command applies to.
	NumberOfSessions uint32
	// MBZ is the 8-octet must-be-zero region.
	MBZ [8]byte
	// HMAC is the 16-octet authenticator.
	HMAC [16]byte
}

// Kind returns KindStartSessions or KindStopSessions based on Command.
func (s *SessionControl) Kind() Kind {
	if s.Command == CommandStopSessions {
		return KindStopSessions
	}
	return KindStartSessions
}

// Size implements Message.
func (*SessionControl) Size() int { return StartSessionsSize }

// MarshalBinary implements encoding.BinaryMarshaler.
func (s *SessionControl) MarshalBinary() ([]byte, error) {
	return s.AppendEncode(nil), nil
}

// AppendEncode implements Message.
func (s *SessionControl) AppendEncode(dst []byte) []byte {
	dst = append(dst, s.Command)
	dst = appendBytes(dst, s.Reserved[:])
	dst = appendUint32(dst, s.NumberOfSessions)
	dst = appendBytes(dst, s.MBZ[:])
	dst = appendBytes(dst, s.HMAC[:])
	return dst
}

// Validate applies the strict conformance rules.
func (s *SessionControl) Validate() error {
	if s.Command != CommandStartSessions && s.Command != CommandStopSessions {
		return frameError(ErrCommand, "session-control.command", "command must be 2 (Start) or 3 (Stop), got "+itoa(int(s.Command)))
	}
	if !allZero(s.Reserved[:]) {
		return frameError(ErrReserved, "session-control.reserved", "3-octet MBZ region after command is non-zero")
	}
	if !allZero(s.MBZ[:]) {
		return frameError(ErrReserved, "session-control.mbz", "8-octet MBZ region is non-zero")
	}
	return nil
}

// ParseSessionControl decodes a 32-octet Start/Stop-Sessions frame.  The
// returned message's Kind distinguishes the two commands.
func ParseSessionControl(b []byte) (*SessionControl, error) {
	if err := checkExactLength(b, StartSessionsSize, KindStartSessions); err != nil {
		return nil, err
	}
	s := &SessionControl{
		Command:          b[0],
		NumberOfSessions: binary.BigEndian.Uint32(b[4:8]),
	}
	copy(s.Reserved[:], b[1:4])
	copy(s.MBZ[:], b[8:16])
	copy(s.HMAC[:], b[16:32])
	if err := s.Validate(); err != nil {
		return nil, err
	}
	return s, nil
}

// NewStartSessions builds a strict-conformant Start-Sessions command.
func NewStartSessions(numberOfSessions uint32, hmac []byte) (*SessionControl, error) {
	return newSessionControl(CommandStartSessions, numberOfSessions, hmac)
}

// NewStopSessions builds a strict-conformant Stop-Sessions command.
func NewStopSessions(numberOfSessions uint32, hmac []byte) (*SessionControl, error) {
	return newSessionControl(CommandStopSessions, numberOfSessions, hmac)
}

func newSessionControl(command byte, numberOfSessions uint32, hmac []byte) (*SessionControl, error) {
	s := &SessionControl{Command: command, NumberOfSessions: numberOfSessions}
	if len(hmac) > len(s.HMAC) {
		return nil, frameError(ErrLength, "session-control.hmac", "HMAC must be 16 octets")
	}
	copy(s.HMAC[:], hmac)
	if err := s.Validate(); err != nil {
		return nil, err
	}
	return s, nil
}
