// Package hsrpv2 implements a strict encoder and decoder for Cisco HSRP
// version 2 (TLV based) control messages carried over UDP multicast.
//
// All functions are pure: they hold no package level state, never retain the
// input byte slices and are therefore safe for concurrent use. Every accepted
// message satisfies Marshal(Unmarshal(b)) == b, so a malformed or adversarial
// fragment can never be silently normalized into an active gateway view.
//
// Wire layout (all multi-byte integers are big-endian):
//
//	Common header, 16 bytes:
//	  byte 0    high nibble = version (2), low nibble = opcode
//	  byte 1    state
//	  bytes 2-3 group identifier (0..4095)
//	  byte 4    TTL / hop count
//	  byte 5    IP version identifier (4 or 6)
//	  bytes 6-7 reserved, must be zero
//	  bytes 8-15 sender identifier (uint64)
//
//	TLV chain, each TLV has a two byte Type-Length header where Length counts
//	the value bytes only (it never includes the two header bytes):
//	  type 1 Group State TLV, Length must be 40:
//	    active router IP  [16]byte
//	    standby router IP [16]byte
//	    HelloTime         uint32 (milliseconds)
//	    HoldTime          uint32 (milliseconds)
//	  type 2 Text Authentication TLV, Length must be 8 (clear text password)
//	  type 3 MD5 Authentication TLV, Length must be 26:
//	    flags    uint16
//	    sequence uint32
//	    digest   [16]byte
//	    reserved [4]byte, must be zero
package hsrpv2

import "errors"

// Protocol and sizing constants.
const (
	Version2 uint8 = 2

	HeaderLength    = 16
	tlvHeaderLength = 2

	GroupStateTLVType uint8 = 1
	TextAuthTLVType   uint8 = 2
	MD5AuthTLVType    uint8 = 3

	GroupStateTLVLength = 40
	TextAuthTLVLength   = 8
	MD5AuthTLVLength    = 26

	md5DigestLength   = 16
	md5ReservedLength = 4

	IPv4 uint8 = 4
	IPv6 uint8 = 6

	maxGroupID = 4095
)

// Opcode is the HSRP v2 operation code.
type Opcode uint8

const (
	OpHello  Opcode = 0
	OpCoup   Opcode = 1
	OpResign Opcode = 2
)

// State is the HSRP v2 router state.
type State uint8

const (
	StateInitial State = 0
	StateLearn   State = 1
	StateListen  State = 2
	StateSpeak   State = 4
	StateStandby State = 8
	StateActive  State = 16
)

// Sentinel errors. All failures reported by this package are comparable with
// errors.Is against one of these values.
var (
	ErrShortMessage      = errors.New("hsrpv2: message shorter than the 16 byte header")
	ErrVersion           = errors.New("hsrpv2: version nibble is not 2")
	ErrUnknownOpcode     = errors.New("hsrpv2: opcode is not hello, coup or resign")
	ErrUnknownState      = errors.New("hsrpv2: state is not a defined HSRP state")
	ErrInvalidGroup      = errors.New("hsrpv2: group identifier exceeds 4095")
	ErrIPVersion         = errors.New("hsrpv2: IP version identifier is neither 4 nor 6")
	ErrReservedField     = errors.New("hsrpv2: reserved field is not zero")
	ErrTLVTruncated      = errors.New("hsrpv2: TLV chain is truncated or does not close on a TLV boundary")
	ErrZeroTLVLength     = errors.New("hsrpv2: TLV length is zero")
	ErrUnknownTLVType    = errors.New("hsrpv2: unknown TLV type")
	ErrDuplicateTLV      = errors.New("hsrpv2: TLV type appears more than once")
	ErrMissingGroupState = errors.New("hsrpv2: mandatory Group State TLV is absent")
	ErrGroupStateLength  = errors.New("hsrpv2: Group State TLV length is not 40")
	ErrTextAuthLength    = errors.New("hsrpv2: Text Authentication TLV length is not 8")
	ErrMD5AuthLength     = errors.New("hsrpv2: MD5 Authentication TLV length is not 26")
	ErrMD5Padding        = errors.New("hsrpv2: MD5 Authentication TLV reserved bytes are not zero")
	ErrConflictingAuth   = errors.New("hsrpv2: Text and MD5 authentication TLVs are both present")
	ErrZeroTimer         = errors.New("hsrpv2: HelloTime or HoldTime is zero")
	ErrTimerOrder        = errors.New("hsrpv2: HoldTime must be strictly greater than HelloTime")
	ErrAddressFamily     = errors.New("hsrpv2: Group State address family does not match the IP version identifier")
	ErrNilMessage        = errors.New("hsrpv2: message is nil")
	ErrNilAuth           = errors.New("hsrpv2: authentication TLV is nil")
)
