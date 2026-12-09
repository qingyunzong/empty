package nsqcodec

import (
	"encoding/binary"
	"errors"
	"fmt"
	"io"
)

// ValidateMPUB strictly validates the body of an MPUB command:
//
//	[4-byte big-endian count][count × ([4-byte big-endian size][data])]
//
// Every count and length is checked against the actual body bounds. It
// returns the declared count and the entries region (body[4:]) as views
// into body. The returned error wraps ErrMPUBCount or ErrMPUBBounds.
//
// The count is never used to allocate a count-sized slice: a huge count
// with a small body is rejected up front because each entry needs at least
// four bytes of length prefix.
func ValidateMPUB(body []byte) (count uint32, entries []byte, err error) {
	if len(body) < 4 {
		return 0, nil, protocolError("MPUB", 0, ErrMPUBCount,
			"body has %d bytes, need at least the 4-byte count", len(body))
	}
	count = binary.BigEndian.Uint32(body[:4])
	entries = body[4:]

	// Each of the count entries consumes at least its 4-byte length prefix.
	// This rejects count=0xFFFFFFFF against a small outer body without any
	// allocation proportional to count.
	if uint64(count) > uint64(len(entries))/4 {
		return count, entries, protocolError("MPUB", 0, ErrMPUBCount,
			"count=%d cannot fit in %d entry bytes (minimum 4 bytes per message)",
			count, len(entries))
	}

	pos := 0
	for i := uint32(0); i < count; i++ {
		if len(entries)-pos < 4 {
			return count, entries, protocolError("MPUB", 0, ErrMPUBBounds,
				"message %d: missing 4-byte length prefix at entry offset %d", i, pos)
		}
		msgLen := int(binary.BigEndian.Uint32(entries[pos : pos+4]))
		pos += 4
		if msgLen > len(entries)-pos {
			return count, entries, protocolError("MPUB", 0, ErrMPUBBounds,
				"message %d declares %d bytes but only %d remain in outer body",
				i, msgLen, len(entries)-pos)
		}
		pos += msgLen
	}
	if pos != len(entries) {
		return count, entries, protocolError("MPUB", 0, ErrMPUBCount,
			"%d trailing bytes after %d declared messages", len(entries)-pos, count)
	}
	return count, entries, nil
}

// ParseMPUB validates an MPUB body and returns all sub-messages as zero-copy
// views into body. Prefer MPUB.Next / MPUB.ForEach for very large counts to
// avoid materializing the slice of message headers.
func ParseMPUB(body []byte) (uint32, [][]byte, error) {
	count, entries, err := ValidateMPUB(body)
	if err != nil {
		return 0, nil, err
	}
	messages := make([][]byte, 0, 0)
	pos := 0
	for i := uint32(0); i < count; i++ {
		msgLen := int(binary.BigEndian.Uint32(entries[pos : pos+4]))
		pos += 4
		messages = append(messages, entries[pos:pos+msgLen])
		pos += msgLen
	}
	return count, messages, nil
}

// MPUB is a streaming iterator over the sub-messages of one validated MPUB
// body. Message slices alias the decoder's buffer and are valid only until
// the owning Decoder/Stream advances; use MPUB.Messages or Record.Clone to
// retain them.
type MPUB struct {
	// Count is the declared number of sub-messages.
	Count uint32

	raw []byte // full MPUB body, including the 4-byte count prefix
	pos int    // iterator position, starting after the count prefix
}

// newMPUB builds an iterator positioned at the first entry.
func newMPUB(body []byte, count uint32) *MPUB {
	return &MPUB{Count: count, raw: body, pos: 4}
}

// Reset restarts iteration from the first sub-message.
func (m *MPUB) Reset() {
	if m != nil {
		m.pos = 4
	}
}

// Next returns the next sub-message. It returns io.EOF when all messages
// have been consumed. Any bounds violation returns an error wrapping
// ErrMPUBBounds.
func (m *MPUB) Next() ([]byte, error) {
	if m == nil {
		return nil, io.EOF
	}
	if m.pos >= len(m.raw) {
		return nil, io.EOF
	}
	if len(m.raw)-m.pos < 4 {
		return nil, fmt.Errorf("%w: truncated length prefix", ErrMPUBBounds)
	}
	msgLen := int(binary.BigEndian.Uint32(m.raw[m.pos : m.pos+4]))
	m.pos += 4
	if msgLen > len(m.raw)-m.pos {
		return nil, fmt.Errorf("%w: sub-message length %d exceeds remaining %d",
			ErrMPUBBounds, msgLen, len(m.raw)-m.pos)
	}
	msg := m.raw[m.pos : m.pos+msgLen]
	m.pos += msgLen
	return msg, nil
}

// ForEach calls fn for every sub-message in order. If fn returns an error
// iteration stops and that error is returned.
func (m *MPUB) ForEach(fn func(index int, message []byte) error) error {
	m.Reset()
	for i := 0; ; i++ {
		msg, err := m.Next()
		if errors.Is(err, io.EOF) {
			return nil
		}
		if err != nil {
			return err
		}
		if err := fn(i, msg); err != nil {
			return err
		}
	}
}

// Messages materializes all sub-messages as views into the MPUB body.
func (m *MPUB) Messages() ([][]byte, error) {
	if m == nil {
		return nil, nil
	}
	var messages [][]byte
	m.Reset()
	for {
		msg, err := m.Next()
		if errors.Is(err, io.EOF) {
			return messages, nil
		}
		if err != nil {
			return messages, err
		}
		messages = append(messages, msg)
	}
}

// Clone returns an independent copy of the MPUB container with iteration
// reset to the first message.
func (m *MPUB) Clone() *MPUB {
	if m == nil {
		return nil
	}
	clone := &MPUB{Count: m.Count, pos: 4}
	if len(m.raw) > 0 {
		clone.raw = append(make([]byte, 0, len(m.raw)), m.raw...)
	}
	return clone
}
