package openflow

import "errors"

// OpenFlow 1.3.x wire constants.
const (
	Version13        byte   = 4
	HeaderLen               = 8
	MaxFrameLen             = 1 << 16 // uint16 length ceiling, 65535 usable.
	MatchTypeOXM     uint16 = 1
	OXMClassNXM      uint16 = 0x0001
	OXMClassOpenFlow uint16 = 0x8000
	// OXMHasMaskBit is the low-order bit of the field/hasmask byte; the field
	// number occupies the high 7 bits.
	OXMHasMaskBit byte = 1
)

// Multipart message types and flags (OpenFlow 1.3, OFPMP_*).
const (
	OFPTMultipartRequest uint8  = 18
	OFPTMultipartReply   uint8  = 19
	OFPMPFMore           uint16 = 1
	multipartHeaderLen          = 16
)

// Sentinel errors. Errors returned from Reader.Next that are not one of the
// EOF/Truncated values are always fatal: the byte stream has lost framing and
// the connection must be resynced out of band.
var (
	// ErrTruncated is returned when the underlying reader reaches EOF in the
	// middle of a frame or while a multipart sequence is open.
	ErrTruncated = errors.New("openflow: truncated message stream")
	// ErrBadLength means the 8-byte header length field was below HeaderLen.
	ErrBadLength = errors.New("openflow: header length below minimum (8)")
	// ErrBadVersion means a frame advertised a non OpenFlow 1.3 version.
	ErrBadVersion = errors.New("openflow: unsupported OpenFlow version")
	// ErrBodyTruncated means a declared fixed-size structure does not fit in
	// the frame body (read-through past end of message).
	ErrBodyTruncated = errors.New("openflow: body shorter than declared structure")
	// ErrMatchType is returned for an unknown ofp_match type.
	ErrMatchType = errors.New("openflow: unknown match type")
	// ErrMatchLen means the match length is malformed, unaligned or padded
	// with non-zero bytes.
	ErrMatchLen = errors.New("openflow: invalid match length or padding")
	// ErrOXMTruncated means an OXM TLV header or its value/mask runs past the
	// match area.
	ErrOXMTruncated = errors.New("openflow: OXM TLV extends past match area")
	// ErrOXMLength means an OXM length is zero or otherwise invalid.
	ErrOXMLength = errors.New("openflow: invalid OXM length")
	// ErrOXMMask means a mask was supplied for a non-maskable field or the
	// hasmask flag contradicts the payload length.
	ErrOXMMask = errors.New("openflow: invalid OXM mask flag or mask length")
	// ErrOXMUnknown means an unrecognised standard OXM field was rejected by
	// strict validation.
	ErrOXMUnknown = errors.New("openflow: unknown OXM field")
	// ErrMPFlags means reserved multipart flag bits are set.
	ErrMPFlags = errors.New("openflow: reserved multipart flag bits set")
	// ErrMPReorder means a continuation frame does not belong to the open
	// transaction (xid/type mismatch) or a continuation arrives without a
	// starter.
	ErrMPReorder = errors.New("openflow: out-of-order or cross-transaction multipart fragment")
	// ErrMPOverflow means a multipart sequence or the reader buffer budget was
	// exhausted. The offending sequence is discarded, never accumulated.
	ErrMPOverflow = errors.New("openflow: multipart reassembly limit exceeded")
	// ErrMPBody means a multipart frame is too short for its 16-byte header.
	ErrMPBody = errors.New("openflow: multipart frame shorter than 16 bytes")
	// ErrTooLarge means the caller asked to emit a frame bigger than the
	// uint16 OpenFlow length field allows.
	ErrTooLarge = errors.New("openflow: frame exceeds 65535 bytes")
)
