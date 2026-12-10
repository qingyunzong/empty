// Package mbus is a zero-dependency, streaming EN 13757 M-Bus (Meter-Bus)
// codec designed for transparent serial byte streams, such as a TCP
// pass-through link carrying wired M-Bus traffic.
//
// The decoder consumes arbitrary byte chunks — including a single byte at a
// time — and always produces exactly the same frames and errors for the same
// byte sequence, independent of how the sequence is split across Write calls.
// All working memory is preallocated and bounded; the hot path performs no
// heap allocation.
//
// The three EN 13757-2 frame layouts are supported:
//
//   - control (single character) frame: E5
//   - short frame: 10 C A CS 16
//   - long frame:  68 L L 68 C A [user data ...] CS 16
//
// Malformed long frames (mismatched length fields, missing second start
// character, missing stop character, or tampered checksum) never cause
// desynchronization: the stream is re-synchronized at the next plausible
// start character. Optional DIF/VIF record parsing bounds every extension
// chain, so crafted continuation bits can never drive an unbounded loop or an
// out-of-range slice.
package mbus

import "errors"

// Frame layout characters defined by EN 13757-2.
const (
	CharSingle      = 0xE5 // single-character (control / ACK) frame
	CharStartShort  = 0x10 // short frame start
	CharStartLong   = 0x68 // long frame start (also repeated after the length)
	CharStop        = 0x16 // frame stop / sentinel
	MinLongPayload  = 3    // C, A and at least one user-data byte
	MaxLongPayload  = 252  // L fits in one byte; 253..255 are reserved
	MaxLongFrame    = 4 + MaxLongPayload + 2
	wireBufSize     = MaxLongPayload + MaxLongFrame + 1 // disjoint scratch regions
	MaxRecordChains = 10                                // bounded DIF/DIFE and VIF/VIFE extension chains
	MaxRecords      = 128                               // bounded number of records per long frame
)

// FrameType identifies the EN 13757-2 frame layout.
type FrameType uint8

const (
	FrameControl FrameType = iota // E5 single-character frame
	FrameShort                    // 10 ... 16 short frame
	FrameLong                     // 68 L L 68 ... 16 long frame
)

func (t FrameType) String() string {
	switch t {
	case FrameControl:
		return "control"
	case FrameShort:
		return "short"
	case FrameLong:
		return "long"
	default:
		return "unknown"
	}
}

var (
	// ErrLengthMismatch is reported when the two L bytes of a long frame
	// differ.
	ErrLengthMismatch = errors.New("mbus: mismatched long frame length fields")
	// ErrLengthRange is reported when L is outside the permitted range
	// (3..252).
	ErrLengthRange = errors.New("mbus: long frame length out of range")
	// ErrSecondStart is reported when the byte following L L is not 68.
	ErrSecondStart = errors.New("mbus: missing second long frame start character")
	// ErrChecksum is reported when the eight-bit arithmetic checksum does not
	// match the transmitted check byte.
	ErrChecksum = errors.New("mbus: checksum mismatch")
	// ErrStop is reported when the final sentinel byte is not 16.
	ErrStop = errors.New("mbus: missing frame stop character")
	// ErrDIFChain is reported when a DIF/DIFE extension chain exceeds
	// MaxRecordChains or runs past the payload boundary.
	ErrDIFChain = errors.New("mbus: malformed or unbounded DIF extension chain")
	// ErrVIFChain is reported when a VIF/VIFE extension chain exceeds
	// MaxRecordChains or runs past the payload boundary.
	ErrVIFChain = errors.New("mbus: malformed or unbounded VIF extension chain")
	// ErrValueOverflow is reported when the data value extends beyond the
	// payload boundary.
	ErrValueOverflow = errors.New("mbus: record value exceeds frame boundary")
	// ErrRecordCount is reported when a frame contains more than MaxRecords
	// data records.
	ErrRecordCount = errors.New("mbus: too many data records")
)

// FrameError attaches the deterministic byte offset at which a link-layer
// violation was observed to one of the sentinel errors above.
type FrameError struct {
	Offset int64 // zero-based offset of the offending byte in the stream
	Err    error
}

func (e *FrameError) Error() string { return e.Err.Error() }
func (e *FrameError) Unwrap() error { return e.Err }

// Frame is a decoded M-Bus frame. The underlying byte slices alias the
// decoder's internal buffer and are only valid for the duration of the
// OnFrame callback; use Clone to retain a frame.
type Frame struct {
	typ           FrameType
	length        int // long-frame L field; zero otherwise
	raw           []byte
	payload       []byte // C A [user data]
	payloadOff    int    // payload start inside raw
	records       []Record
	recordsParsed bool
	recordErr     error
}

// Type reports the frame layout.
func (f *Frame) Type() FrameType { return f.typ }

// Length returns the long-frame L value, or zero for short and control
// frames.
func (f *Frame) Length() int { return f.length }

// Raw returns the complete on-wire frame, including start and stop
// characters. The slice must not be retained beyond the callback.
func (f *Frame) Raw() []byte { return f.raw }

// Payload returns the checksummed bytes C A [user data]. The slice must not
// be retained beyond the callback.
func (f *Frame) Payload() []byte { return f.payload }

// Control returns the C (control/function) field. It returns zero for a
// single-character control frame.
func (f *Frame) Control() byte {
	if len(f.payload) == 0 {
		return 0
	}
	return f.payload[0]
}

// Address returns the A (primary address) field. It returns zero for a
// single-character control frame.
func (f *Frame) Address() byte {
	if len(f.payload) < 2 {
		return 0
	}
	return f.payload[1]
}

// UserData returns the long-frame user-data bytes following C and A. It is
// empty for short and control frames.
func (f *Frame) UserData() []byte {
	if len(f.payload) <= 2 {
		return nil
	}
	return f.payload[2:]
}

// RecordParseError returns the error encountered while eagerly parsing
// DIF/VIF records, or nil when parsing is disabled or succeeded.
func (f *Frame) RecordParseError() error { return f.recordErr }

// Records returns the parsed data records. It is empty unless record parsing
// was enabled, or ParseRecords / Clone has been invoked.
func (f *Frame) Records() []Record { return f.records }

// Clone returns an independent, heap-allocated copy of the frame. Cloning a
// long frame re-parses its records so that record slices alias the copy.
func (f *Frame) Clone() *Frame {
	cp := &Frame{
		typ:    f.typ,
		length: f.length,
		raw:    append([]byte(nil), f.raw...),
	}
	cp.payloadOff = f.payloadOff
	cp.payload = cp.raw[cp.payloadOff : cp.payloadOff+len(f.payload)]
	if f.recordsParsed {
		cp.records, cp.recordErr = ParseRecords(cp.payload)
		cp.recordsParsed = true
	}
	return cp
}

// Record is one parsed DIF/VIF data record. DIF, VIF and Data alias the frame
// buffer and are only valid during the OnFrame callback, or until the owning
// cloned frame is released.
type Record struct {
	DIF       byte   // primary data information field
	DIFExt    []byte // DIFE extension bytes (bit 7 of each DIF/DIFE set)
	VIF       byte   // primary value information field
	VIFExt    []byte // VIFE extension bytes, including a secondary VIF
	Secondary bool   // a 0x7F secondary VIF prefix is present
	Data      []byte // encoded value bytes, length derived from the DIF/VIF
	dataLen   int
	difStart  int
	difLen    int
	vifStart  int
	vifLen    int
	dataStart int
}

// checksum returns the eight-bit arithmetic sum of b.
func checksum(b []byte) byte {
	var sum byte
	for _, v := range b {
		sum += v
	}
	return sum
}
