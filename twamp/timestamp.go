package twamp

import (
	"encoding/binary"
	"time"
)

// ntpEpochOffset is the number of seconds between the NTP epoch
// (1900-01-01 00:00:00 UTC) and the Unix epoch (1970-01-01).
const ntpEpochOffset = 2208988800

// Timestamp is the TWAMP/NTP 64-bit timestamp used in Start-Time, Timeout
// and Server-Start Start-Time fields: a 32-bit big-endian seconds count since
// 1900-01-01 and a 32-bit unsigned fractional second (2^-32 s units).
//
// The zero value is a valid wire timestamp (all bits zero); truncation of the
// containing frame is reported as ErrTruncated by the frame parsers.
type Timestamp struct {
	Seconds  uint32
	Fraction uint32
}

// Encode writes the 8-octet big-endian timestamp into b at offset 0.  It panics
// if b is shorter than 8; callers use AppendEncode which sizes correctly.
func (t Timestamp) Encode(b []byte) {
	binary.BigEndian.PutUint32(b[0:4], t.Seconds)
	binary.BigEndian.PutUint32(b[4:8], t.Fraction)
}

// AppendEncode appends the 8-octet timestamp to dst and returns the result.
func (t Timestamp) AppendEncode(dst []byte) []byte {
	var buf [8]byte
	t.Encode(buf[:])
	return append(dst, buf[:]...)
}

// DecodeTimestamp reads an 8-octet big-endian timestamp from b.  The caller
// must guarantee len(b) >= 8.
func DecodeTimestamp(b []byte) Timestamp {
	return Timestamp{
		Seconds:  binary.BigEndian.Uint32(b[0:4]),
		Fraction: binary.BigEndian.Uint32(b[4:8]),
	}
}

// Time converts the timestamp to a time.Time in UTC.  Fractional precision is
// retained to nanosecond resolution (the NTP fraction is ~233 ps per tick).
func (t Timestamp) Time() time.Time {
	secs := int64(t.Seconds) - ntpEpochOffset
	nsec := int64(float64(t.Fraction) * 1e9 / (1 << 32))
	return time.Unix(secs, nsec).UTC()
}

// NewTimestamp builds a Timestamp from a time.Time.  Times before the NTP
// epoch are clamped to zero seconds.
func NewTimestamp(t time.Time) Timestamp {
	t = t.UTC()
	unix := t.Unix()
	secs := uint32(0)
	if unix+ntpEpochOffset > 0 {
		secs = uint32(unix + ntpEpochOffset)
	}
	nsec := int64(t.Nanosecond())
	frac := uint32(uint64(nsec) * (1 << 32) / 1e9)
	return Timestamp{Seconds: secs, Fraction: frac}
}

// IsZero reports whether all timestamp bits are zero.
func (t Timestamp) IsZero() bool { return t.Seconds == 0 && t.Fraction == 0 }
