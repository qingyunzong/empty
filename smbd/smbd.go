// Package smbd implements streaming decoding and encoding of SMB Direct
// (MS-SMBD) protocol frames for bypass-audit file storage proxies.
//
// The package supports the SMBD negotiation request/response headers and
// the data transfer message. A Decoder incrementally consumes a byte
// stream for one direction of a connection and yields complete frames,
// while strictly rejecting malformed input (illegal versions, zero or
// inverted version ranges, out-of-bounds data offsets/lengths, illegal
// credit/flag combinations) instead of blocking or crashing.
package smbd

import "errors"

// HeaderSize is the fixed size in bytes of the SMBD negotiation request
// header and the SMBD data transfer message header.
const HeaderSize = 24

// negotiateResponseSize is the fixed size of the SMBD negotiation
// response header.
const negotiateResponseSize = 36

// Protocol versions defined by MS-SMBD.
const (
	// Version1 is SMB Direct 1.0.
	Version1 uint16 = 0x0100
	// Version0xFF is the SMB Direct 0xFF dialect used during negotiation.
	Version0xFF uint16 = 0x00FF
)

// Flags for the data transfer message.
const (
	// FlagResponseRequested indicates the sender requests an immediate
	// response from the peer.
	FlagResponseRequested uint16 = 0x0001
)

// DefaultMaxBuffer is the default upper bound, in bytes, of the
// per-connection reassembly buffer held by a Decoder (4 MiB).
const DefaultMaxBuffer = 4 << 20

// Stable rejection errors returned by decoders and encoders. Use
// errors.Is to match them.
var (
	// ErrInvalidVersion indicates an unknown or unsupported protocol
	// version value.
	ErrInvalidVersion = errors.New("smbd: invalid protocol version")
	// ErrVersionRange indicates a zero or inverted min/max version range,
	// or a negotiated version outside the offered range.
	ErrVersionRange = errors.New("smbd: invalid min/max version range")
	// ErrDataOffset indicates a data offset smaller than the fixed
	// header, or a nonzero offset for an empty payload.
	ErrDataOffset = errors.New("smbd: invalid data offset")
	// ErrDataLength indicates a data length that overflows or exceeds
	// the bytes available in the message.
	ErrDataLength = errors.New("smbd: invalid data length")
	// ErrRemainingLength indicates RemainingDataLength is nonzero while
	// the message carries no payload.
	ErrRemainingLength = errors.New("smbd: remaining data length conflicts with data length")
	// ErrCredits indicates an illegal credits value, such as a zero
	// CreditsGranted in a data transfer message.
	ErrCredits = errors.New("smbd: invalid credits")
	// ErrFlags indicates undefined flag bits are set.
	ErrFlags = errors.New("smbd: invalid flags")
	// ErrTruncated indicates the stream ended in the middle of a frame.
	ErrTruncated = errors.New("smbd: truncated frame")
	// ErrBufferOverflow indicates the reassembly buffer exceeded the
	// configured limit, or a single frame can never fit within it.
	ErrBufferOverflow = errors.New("smbd: receive buffer limit exceeded")
)

// Role identifies which peer of a connection a Decoder is auditing.
type Role int

const (
	// RoleInitiator audits the client-to-server direction: the stream
	// starts with a negotiation request followed by data transfer
	// messages.
	RoleInitiator Role = iota
	// RoleAcceptor audits the server-to-client direction: the stream
	// starts with a negotiation response followed by data transfer
	// messages.
	RoleAcceptor
)

// Frame is any decoded SMBD frame: *NegotiateRequest, *NegotiateResponse
// or *DataTransfer.
type Frame interface {
	// validate checks protocol-level invariants before encoding.
	validate() error
	// appendTo encodes the frame onto dst. Callers must have validated.
	appendTo(dst []byte) []byte
}

// validVersion reports whether v is a defined SMBD protocol version.
func validVersion(v uint16) bool {
	return v == Version1 || v == Version0xFF
}
