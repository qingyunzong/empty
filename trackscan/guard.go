package trackscan

import (
	"errors"
	"fmt"
)

// ErrDone is returned by Scanner.Feed and StreamScanner.Feed after an
// end-of-track marker or a completed stream has been consumed.
var ErrDone = errors.New("trackscan: stream completed")

// ViolationCode identifies the kind of malformed input detected.
type ViolationCode int

const (
	// CodeTruncatedInput: the feed ended in the middle of a delta-time or
	// event and no more bytes can realign the parser.
	CodeTruncatedInput ViolationCode = iota + 1
	// CodeVLQTooLong: a variable-length quantity exceeds four bytes.
	CodeVLQTooLong
	// CodeImplicitStatus: a data byte appears where a status byte is
	// required and no running status has been established yet.
	CodeImplicitStatus
	// CodePayloadOverflow: an extended event declares a payload that
	// extends beyond the physical end of its track.
	CodePayloadOverflow
	// CodeUnknownStatus: a status byte with no defined message encoding.
	CodeUnknownStatus
	// CodeTrailingData: bytes follow an end-of-track marker within the
	// physical track payload.
	CodeTrailingData
	// CodeContainer: the outer container framing is malformed.
	CodeContainer
	// CodeBufferLimit: a retained fragment exceeds the configured buffer
	// limit, indicating an unbounded or hostile stream.
	CodeBufferLimit
	// CodeInternal: a defensive recovery from an unexpected parser
	// condition. This code must never appear for well-formed input.
	CodeInternal
)

// String returns a stable human-readable name for the code.
func (c ViolationCode) String() string {
	switch c {
	case CodeTruncatedInput:
		return "truncated-input"
	case CodeVLQTooLong:
		return "vlq-too-long"
	case CodeImplicitStatus:
		return "implicit-status-without-running-state"
	case CodePayloadOverflow:
		return "payload-overflow"
	case CodeUnknownStatus:
		return "unknown-status"
	case CodeTrailingData:
		return "trailing-data-after-end"
	case CodeContainer:
		return "container-framing"
	case CodeBufferLimit:
		return "buffer-limit-exceeded"
	case CodeInternal:
		return "internal-recovery"
	default:
		return fmt.Sprintf("violation-%d", int(c))
	}
}

// Violation is a structured record of one malformed-input condition.
//
// TrackID is zero for single-track Scanners constructed directly. Offset is
// the absolute byte offset relative to the start of the track payload.
// Declared and Available carry the boundary arithmetic for payload overflow
// conditions and are zero otherwise.
type Violation struct {
	Code      ViolationCode
	TrackID   uint32
	Offset    int
	Byte      byte
	Declared  int
	Available int
	Message   string
}

// Error implements the error interface.
func (v Violation) Error() string {
	if v.Declared != 0 || v.Available != 0 {
		return fmt.Sprintf("trackscan: %s at track=%d offset=%d byte=0x%02x declared=%d available=%d: %s",
			v.Code, v.TrackID, v.Offset, v.Byte, v.Declared, v.Available, v.Message)
	}
	return fmt.Sprintf("trackscan: %s at track=%d offset=%d byte=0x%02x: %s",
		v.Code, v.TrackID, v.Offset, v.Byte, v.Message)
}

// Guard bounds every read to the physical extent of one track. A Guard with
// physicalLen <= 0 represents an unbounded single-track parser; bounded
// tracks always set physicalLen to the exact payload length declared by the
// container, so no read can ever slice past the physical end.
type Guard struct {
	trackID     uint32
	physicalLen int
}

// NewGuard creates a Guard for a track with the given identifier and exact
// physical payload length. A non-positive length yields an unbounded guard.
func NewGuard(trackID uint32, physicalLen int) Guard {
	return Guard{trackID: trackID, physicalLen: physicalLen}
}

// TrackID reports the identifier guarded.
func (g Guard) TrackID() uint32 { return g.trackID }

// Bounded reports whether a physical limit is enforced.
func (g Guard) Bounded() bool { return g.physicalLen > 0 }

// PhysicalLen reports the enforced physical length, or zero when unbounded.
func (g Guard) PhysicalLen() int {
	if g.physicalLen <= 0 {
		return 0
	}
	return g.physicalLen
}

// Fits reports whether a region of n bytes starting at track-relative offset
// off lies fully inside the physical track. Unbounded guards accept any
// non-negative region.
func (g Guard) Fits(off, n int) bool {
	if off < 0 || n < 0 {
		return false
	}
	if g.physicalLen <= 0 {
		return true
	}
	end := off + n
	if end < off { // integer overflow protection
		return false
	}
	return end <= g.physicalLen
}

// Remaining reports how many physical bytes exist at or after off. Unbounded
// guards return -1.
func (g Guard) Remaining(off int) int {
	if g.physicalLen <= 0 {
		return -1
	}
	if off < 0 || off >= g.physicalLen {
		return 0
	}
	return g.physicalLen - off
}

// Slice returns b[off:off+n] after validating the region against both the
// guard and the actual slice capacity. It never panics on malformed indices;
// ok is false when the region is not fully readable.
func (g Guard) Slice(b []byte, off, n int) (out []byte, ok bool) {
	if !g.Fits(off, n) || off+n > len(b) {
		return nil, false
	}
	return b[off : off+n], true
}

// Byte reads the byte at off, validating both the guard and the slice.
func (g Guard) Byte(b []byte, off int) (v byte, ok bool) {
	if !g.Fits(off, 1) || off >= len(b) {
		return 0, false
	}
	return b[off], true
}

func (g Guard) violation(code ViolationCode, off int, b byte, declared, available int, msg string) Violation {
	return Violation{
		Code:      code,
		TrackID:   g.trackID,
		Offset:    off,
		Byte:      b,
		Declared:  declared,
		Available: available,
		Message:   msg,
	}
}

// maxVLQBytes is the hard limit on variable-length quantity encoding.
const maxVLQBytes = 4

// vlqResult is the outcome of a bounded VLQ decode attempt.
type vlqResult struct {
	value    int
	consumed int
	done     bool
	viol     *Violation
}

// decodeVLQ decodes a big-endian VLQ starting at rel within buf, where base
// is the track-relative offset of buf[0]. It never indexes outside buf or
// the guarded track. done is false when more bytes are required to finish
// the quantity; a non-nil viol marks an over-long encoding and gives the
// absolute offset of the offending fifth continuation byte.
func (g Guard) decodeVLQ(buf []byte, base, rel int) vlqResult {
	var value int
	for i := 0; i < maxVLQBytes; i++ {
		cur, ok := g.Byte(buf, rel+i)
		if !ok {
			return vlqResult{done: false}
		}
		value = (value << 7) | int(cur&0x7f)
		if cur&0x80 == 0 {
			return vlqResult{value: value, consumed: i + 1, done: true}
		}
	}
	// Four continuation bytes already; a fifth continuation would make the
	// encoding exceed the legal four-byte limit.
	cur, ok := g.Byte(buf, rel+maxVLQBytes)
	if !ok {
		return vlqResult{done: false}
	}
	off := base + rel + maxVLQBytes
	viol := g.violation(CodeVLQTooLong, off, cur, maxVLQBytes+1, g.Remaining(off),
		"variable-length quantity exceeds four bytes")
	return vlqResult{consumed: maxVLQBytes + 1, done: true, viol: &viol}
}

// channelDataLen returns the number of data bytes following a channel
// status, or -1 for statuses outside the channel range.
func channelDataLen(status byte) int {
	switch status >> 4 {
	case 0x8, 0x9, 0xA, 0xB, 0xE:
		return 2
	case 0xC, 0xD:
		return 1
	default:
		return -1
	}
}
