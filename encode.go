package openvpnframe

import "encoding/binary"

// ControlSpec describes a control/ACK frame to encode.
type ControlSpec struct {
	// Opcode must be a control-class opcode; zero defaults to OpcodeControlV1.
	Opcode Opcode
	// KeyID is masked to the low 3 bits.
	KeyID uint8
	// LocalSession is the sender's 8-byte session ID.
	LocalSession SessionID
	// Sequence is the outer Packet-ID (message sequence).
	Sequence uint32
	// ACKs are the Packet-IDs carried in the variable ACK array (0..255).
	ACKs []uint32
	// RemoteSession is the 8-byte peer session ID the ACKs refer to.
	RemoteSession SessionID
	// Message is the optional control-message payload after the header.
	Message []byte
	// AuthLen reserves a trailing authentication tail of this length. When
	// AuthTail is supplied its length must equal AuthLen (or AuthLen is
	// inferred from it). A zero AuthTail with AuthLen > 0 emits zero bytes,
	// which the caller may replace with a computed HMAC.
	AuthLen int
	// AuthTail is an optional explicit authentication tail.
	AuthTail []byte
}

// EncodeControl serializes a control/ACK frame into a freshly allocated,
// exactly-sized buffer. The produced frame passes ParseHeader/Decode with the
// matching auth-tail policy.
func EncodeControl(spec ControlSpec) ([]byte, error) {
	if spec.Opcode == 0 {
		spec.Opcode = OpcodeControlV1
	}
	if !spec.Opcode.Control() {
		return nil, boundaryError(ErrOpcodeClass, "opcode", offsetFirstByte, 1, 0)
	}
	if len(spec.ACKs) > MaxAckCount {
		return nil, boundaryError(ErrAckCountTooLarge, "ack-count", offsetAckCount,
			MaxAckCount, len(spec.ACKs))
	}

	authLen := spec.AuthLen
	switch {
	case len(spec.AuthTail) > 0 && authLen == 0:
		authLen = len(spec.AuthTail)
	case len(spec.AuthTail) > 0 && len(spec.AuthTail) != authLen:
		return nil, boundaryError(ErrAuthLengthMismatch, "auth-tail", 0,
			authLen, len(spec.AuthTail))
	case authLen < 0:
		return nil, boundaryError(ErrInvalidAuthLength, "auth-tail", 0, authLen, 0)
	}

	ackBytes := len(spec.ACKs) * ackEntrySize
	size := MinControlHeaderLen + ackBytes + len(spec.Message) + authLen
	buf := make([]byte, size)

	buf[offsetFirstByte] = FirstByte(spec.Opcode, spec.KeyID)
	copy(buf[offsetLocalSession:offsetSequence], spec.LocalSession[:])
	binary.BigEndian.PutUint32(buf[offsetSequence:offsetAckCount], spec.Sequence)
	buf[offsetAckCount] = byte(len(spec.ACKs))

	off := offsetAckArray
	for _, id := range spec.ACKs {
		binary.BigEndian.PutUint32(buf[off:off+ackEntrySize], id)
		off += ackEntrySize
	}
	copy(buf[off:off+remoteSessionSize], spec.RemoteSession[:])
	off += remoteSessionSize

	copy(buf[off:], spec.Message)
	off += len(spec.Message)
	if authLen > 0 {
		copy(buf[off:off+authLen], spec.AuthTail)
	}
	return buf, nil
}

// AppendControl encodes spec and appends it to dst, returning the extended
// buffer. It is a convenience for callers that assemble a stream of frames.
func AppendControl(dst []byte, spec ControlSpec) ([]byte, error) {
	encoded, err := EncodeControl(spec)
	if err != nil {
		return dst, err
	}
	return append(dst, encoded...), nil
}

// EncodeDataV2 serializes a P_DATA_V2 header (first byte + 4-byte peer
// session ID) followed by payload and an optional explicit auth tail.
func EncodeDataV2(keyID uint8, peer PeerSessionID, payload, authTail []byte) []byte {
	size := 1 + PeerSessionIDSize + len(payload) + len(authTail)
	buf := make([]byte, size)
	buf[0] = FirstByte(OpcodeDataV2, keyID)
	copy(buf[1:1+PeerSessionIDSize], peer[:])
	off := 1 + PeerSessionIDSize
	copy(buf[off:], payload)
	off += len(payload)
	copy(buf[off:], authTail)
	return buf
}
