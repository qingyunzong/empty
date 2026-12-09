// Package llmnr implements a hardened encoder and decoder for LLMNR packets
// (RFC 4795).
//
// All parsing is bounds-checked and allocation-free on the hot path when a
// caller reuses a Message with DecodeInto. The decoder never panics on
// adversarial input: truncated packets, contradictory section counts,
// over-length labels and names, malformed compression pointers and cyclic
// label chains are all reported as errors.
package llmnr

import "errors"

// HeaderLen is the fixed 12-octet LLMNR header (RFC 4795 section 2.1).
const HeaderLen = 12

// Wire limits for LLMNR names.
const (
	MaxLabelLen = 63
	MaxNameLen  = 255

	// pointerMask isolates the 14-bit offset of a compression pointer.
	pointerMask = 0x3FFF
	// maxPointerHops bounds compression-pointer expansion as defense in
	// depth; legal pointers always point backwards, so this only guards
	// hand-crafted pathological frames.
	maxPointerHops = 255
)

// Header flag bits inside the two-octet LLMNR flags field.
const (
	FlagQR uint16 = 1 << 15 // query (0) or response (1)
	FlagC  uint16 = 1 << 7  // conflict
	FlagTC uint16 = 1 << 6  // truncation
	FlagT  uint16 = 1 << 5  // tentative

	opcodeMask uint16 = 0x7800
	rcodeMask  uint16 = 0x000F
	reservedZ  uint16 = 0x0010
)

// Standard DNS resource-record type and class values used with LLMNR.
const (
	TypeA     uint16 = 1
	TypeNS    uint16 = 2
	TypeCNAME uint16 = 5
	TypeSOA   uint16 = 6
	TypePTR   uint16 = 12
	TypeTXT   uint16 = 16
	TypeAAAA  uint16 = 28
	TypeSRV   uint16 = 33

	ClassIN uint16 = 1
)

// Errors returned while decoding. All failures remain matchable with
// errors.Is.
var (
	ErrShortPacket        = errors.New("llmnr: packet shorter than 12-byte header")
	ErrIllegalTentative   = errors.New("llmnr: T (tentative) bit must be zero")
	ErrReservedSet        = errors.New("llmnr: reserved opcode or Z bit set")
	ErrQueryRCode         = errors.New("llmnr: RCODE must be zero in a query")
	ErrQueryFlag          = errors.New("llmnr: C and TC bits must be zero in a query")
	ErrContradictoryCount = errors.New("llmnr: section count violates LLMNR constraints")
	ErrTruncated          = errors.New("llmnr: truncated section, packet ends early")
	ErrTrailingBytes      = errors.New("llmnr: trailing bytes after last section")
	ErrLabelTooLong       = errors.New("llmnr: label exceeds 63 octets")
	ErrNameTooLong        = errors.New("llmnr: name exceeds 255 octets")
	ErrReservedLabelType  = errors.New("llmnr: reserved/extended label type is not allowed")
	ErrPointerOutOfBounds = errors.New("llmnr: compression pointer points outside packet")
	ErrPointerForward     = errors.New("llmnr: compression pointer must point backwards")
	ErrPointerCycle       = errors.New("llmnr: cyclic compression pointer chain")
	ErrRDataOutOfBounds   = errors.New("llmnr: RDATA length crosses packet boundary")
	ErrNameEmpty          = errors.New("llmnr: empty label")
	ErrBadName            = errors.New("llmnr: invalid name")
	ErrFrameTooLarge      = errors.New("llmnr: TCP frame exceeds configured limit")
	ErrEmptyTCPFrame      = errors.New("llmnr: TCP frame length must be non-zero")
	ErrIncompleteFrame    = errors.New("llmnr: incomplete TCP frame")
	ErrCountOverflow      = errors.New("llmnr: section count too large to represent")
)
