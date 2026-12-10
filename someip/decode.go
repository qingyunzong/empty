package someip

import (
	"encoding/binary"
	"sort"
	"time"
)

const (
	// DefaultMemoryLimit is the default upper bound in bytes for the
	// sum of the pending stream buffer and all TP reassembly buffers
	// held by one Decoder.
	DefaultMemoryLimit = 4 << 20 // 4 MiB
	// DefaultSessionTimeout is the default lifetime of an incomplete
	// TP session since its last received segment.
	DefaultSessionTimeout = 10 * time.Second
	// DefaultMaxSessions is the default maximum number of concurrent
	// incomplete TP sessions.
	DefaultMaxSessions = 1024
)

// Stats reports decoder counters and current memory usage.
type Stats struct {
	Frames          uint64 // frames fully parsed
	Messages        uint64 // messages delivered (incl. reassembled TP)
	TPSegments      uint64 // TP segments accepted
	TPReassembled   uint64 // TP sessions completed
	TPExpired       uint64 // TP sessions dropped by timeout
	PendingBytes    int    // bytes buffered awaiting a complete frame
	ReassemblyBytes int    // bytes held by incomplete TP sessions
	Sessions        int    // incomplete TP sessions
}

// Option configures a Decoder.
type Option func(*Decoder)

// WithMemoryLimit sets the hard bound in bytes for pending stream data
// plus TP reassembly buffers. Default DefaultMemoryLimit (4 MiB).
func WithMemoryLimit(bytes int) Option {
	return func(d *Decoder) {
		if bytes > 0 {
			d.memLimit = bytes
		}
	}
}

// WithSessionTimeout sets the lifetime of an incomplete TP session
// after its last segment. Default DefaultSessionTimeout.
func WithSessionTimeout(timeout time.Duration) Option {
	return func(d *Decoder) {
		if timeout > 0 {
			d.timeout = timeout
		}
	}
}

// WithMaxSessions sets the maximum number of concurrent incomplete TP
// sessions. Default DefaultMaxSessions.
func WithMaxSessions(n int) Option {
	return func(d *Decoder) {
		if n > 0 {
			d.maxSessions = n
		}
	}
}

// WithClock overrides the time source used for TP session timeouts,
// mainly for testing. Default time.Now.
func WithClock(now func() time.Time) Option {
	return func(d *Decoder) {
		if now != nil {
			d.now = now
		}
	}
}

// Decoder incrementally decodes a SOME/IP byte stream. It is not safe
// for concurrent use; run one Decoder per stream or goroutine.
//
// Decoding is deterministic: feeding the same byte stream as a whole,
// in random chunks, or byte-by-byte yields the same messages and the
// same error at the same absolute stream offset.
type Decoder struct {
	buf         []byte
	off         int64
	memLimit    int
	timeout     time.Duration
	maxSessions int
	now         func() time.Time

	sessions map[tpKey]*tpSession
	reasm    int

	stats Stats
	err   error
}

// NewDecoder creates a Decoder with the given options.
func NewDecoder(opts ...Option) *Decoder {
	d := &Decoder{
		memLimit:    DefaultMemoryLimit,
		timeout:     DefaultSessionTimeout,
		maxSessions: DefaultMaxSessions,
		now:         time.Now,
		sessions:    make(map[tpKey]*tpSession),
	}
	for _, opt := range opts {
		opt(d)
	}
	return d
}

// MemoryLimit returns the configured memory bound in bytes.
func (d *Decoder) MemoryLimit() int { return d.memLimit }

// Stats returns a snapshot of decoder counters and memory usage.
func (d *Decoder) Stats() Stats {
	s := d.stats
	s.PendingBytes = len(d.buf)
	s.ReassemblyBytes = d.reasm
	s.Sessions = len(d.sessions)
	return s
}

// Feed consumes the next chunk of the stream and returns all messages
// completed by it. A nil chunk is legal and only triggers TP session
// timeout reaping.
//
// On protocol violation Feed returns the messages decoded so far
// together with a *Error; the decoder then enters a failed state,
// releases all buffers, and every subsequent Feed returns the same
// error. The peer connection should be dropped.
func (d *Decoder) Feed(p []byte) ([]Message, error) {
	if d.err != nil {
		return nil, d.err
	}
	d.reap()
	out, err := d.parse()
	if err != nil {
		return out, err
	}
	if len(p) == 0 {
		return out, nil
	}
	if len(d.buf)+len(p)+d.reasm > d.memLimit {
		return out, d.fail(ErrBufferLimit)
	}
	d.buf = append(d.buf, p...)
	d.compact()
	more, err := d.parse()
	if err != nil {
		return append(out, more...), err
	}
	return append(out, more...), nil
}

// fail records a terminal error at the current frame offset and
// releases all buffered state.
func (d *Decoder) fail(err error) error {
	ferr := &Error{Offset: d.off, Err: err}
	d.err = ferr
	d.buf = nil
	d.sessions = nil
	d.reasm = 0
	return ferr
}

// compact keeps the pending buffer's capacity inside the memory limit.
func (d *Decoder) compact() {
	if cap(d.buf) > d.memLimit {
		nb := make([]byte, len(d.buf))
		copy(nb, d.buf)
		d.buf = nb
	}
}

// parse consumes all complete frames from d.buf.
func (d *Decoder) parse() ([]Message, error) {
	var out []Message
	for len(d.buf) >= HeaderSize {
		length := binary.BigEndian.Uint32(d.buf[4:8])
		if length < lengthFieldMin {
			return out, d.fail(ErrLengthTooSmall)
		}
		frame := 8 + int(length)
		if int64(frame)+int64(d.reasm) > int64(d.memLimit) {
			return out, d.fail(ErrFrameTooLarge)
		}
		if len(d.buf) < frame {
			break
		}
		h := frameHeader{
			messageID: binary.BigEndian.Uint32(d.buf[0:4]),
			requestID: binary.BigEndian.Uint32(d.buf[8:12]),
			protocol:  d.buf[12],
			iface:     d.buf[13],
			mtype:     MessageType(d.buf[14]),
			rcode:     ReturnCode(d.buf[15]),
		}
		if err := h.validate(); err != nil {
			return out, d.fail(err)
		}
		payload := d.buf[HeaderSize:frame]
		if h.mtype.TP() {
			msg, done, err := d.feedSegment(&h, payload)
			if err != nil {
				return out, d.fail(err)
			}
			if done {
				out = append(out, *msg)
			}
		} else {
			m := Message{
				MessageID:        h.messageID,
				RequestID:        h.requestID,
				InterfaceVersion: h.iface,
				MessageType:      h.mtype,
				ReturnCode:       h.rcode,
				Payload:          append([]byte(nil), payload...),
			}
			out = append(out, m)
			d.stats.Messages++
		}
		d.stats.Frames++
		d.off += int64(frame)
		d.buf = d.buf[frame:]
	}
	if len(d.buf) == 0 && d.buf != nil {
		d.buf = d.buf[:0]
	}
	return out, nil
}

type frameHeader struct {
	messageID uint32
	requestID uint32
	protocol  uint8
	iface     uint8
	mtype     MessageType
	rcode     ReturnCode
}

func (h *frameHeader) validate() error {
	if h.protocol != ProtocolVersion {
		return ErrProtocolVersion
	}
	if !h.mtype.Valid() {
		return ErrMessageType
	}
	m := Message{MessageType: h.mtype, ReturnCode: h.rcode}
	return m.validateRC()
}

// tpKey identifies a TP session: all segments of one segmented
// message share message ID and request ID.
type tpKey struct {
	messageID uint32
	requestID uint32
}

type tpSegment struct {
	off  int
	data []byte
}

type tpSession struct {
	hdr   frameHeader
	segs  []tpSegment // sorted by off, non-overlapping
	bytes int
	total int // -1 until the final segment announces it
	last  time.Time
}

// feedSegment validates and buffers one TP segment, returning the
// reassembled message once the session is complete.
func (d *Decoder) feedSegment(h *frameHeader, payload []byte) (*Message, bool, error) {
	if len(payload) < TPHeaderSize {
		return nil, false, ErrTPSegmentShort
	}
	tp := binary.BigEndian.Uint32(payload[:TPHeaderSize])
	if tp&tpReservedMask != 0 {
		return nil, false, ErrTPReservedBits
	}
	// 28-bit offset in 16-byte units, converted to bytes.
	off := int(tp&tpOffsetMask) >> 4 * TPSegmentAlignment
	more := tp&tpMoreFlag != 0
	data := payload[TPHeaderSize:]
	if len(data) == 0 {
		return nil, false, ErrTPEmptySegment
	}
	if more && len(data)%TPSegmentAlignment != 0 {
		return nil, false, ErrTPMisaligned
	}
	end := off + len(data)
	if end > d.memLimit {
		return nil, false, ErrBufferLimit
	}

	key := tpKey{messageID: h.messageID, requestID: h.requestID}
	s := d.sessions[key]
	if s == nil {
		if len(d.sessions) >= d.maxSessions {
			return nil, false, ErrTooManySessions
		}
		s = &tpSession{hdr: *h, total: -1}
		d.sessions[key] = s
	} else if s.hdr.protocol != h.protocol || s.hdr.iface != h.iface ||
		s.hdr.mtype != h.mtype || s.hdr.rcode != h.rcode {
		return nil, false, ErrTPInconsistent
	}

	if !more {
		if s.total >= 0 && s.total != end {
			return nil, false, ErrTPInconsistent
		}
		s.total = end
	}
	if end > s.total && s.total >= 0 {
		return nil, false, ErrTPOutOfRange
	}

	i := sort.Search(len(s.segs), func(i int) bool { return s.segs[i].off >= off })
	if i < len(s.segs) && s.segs[i].off < end {
		return nil, false, ErrTPOverlap
	}
	if i > 0 && s.segs[i-1].off+len(s.segs[i-1].data) > off {
		return nil, false, ErrTPOverlap
	}

	if d.reasm+len(data)+len(d.buf) > d.memLimit {
		return nil, false, ErrBufferLimit
	}
	cp := make([]byte, len(data))
	copy(cp, data)
	s.segs = append(s.segs, tpSegment{})
	copy(s.segs[i+1:], s.segs[i:])
	s.segs[i] = tpSegment{off: off, data: cp}
	s.bytes += len(cp)
	s.last = d.now()
	d.reasm += len(cp)
	d.stats.TPSegments++

	// Segments are non-overlapping and inside [0, total): byte count
	// equal to the announced total implies contiguous coverage.
	if s.total >= 0 && s.bytes == s.total {
		full := make([]byte, 0, s.total)
		for _, sg := range s.segs {
			full = append(full, sg.data...)
		}
		msg := &Message{
			MessageID:        key.messageID,
			RequestID:        key.requestID,
			InterfaceVersion: s.hdr.iface,
			MessageType:      s.hdr.mtype,
			ReturnCode:       s.hdr.rcode,
			Payload:          full,
		}
		delete(d.sessions, key)
		d.reasm -= s.bytes
		d.stats.TPReassembled++
		d.stats.Messages++
		return msg, true, nil
	}
	return nil, false, nil
}

// reap drops TP sessions that have seen no segment within the
// configured timeout, freeing their buffers.
func (d *Decoder) reap() {
	if len(d.sessions) == 0 {
		return
	}
	now := d.now()
	for k, s := range d.sessions {
		if now.Sub(s.last) > d.timeout {
			d.reasm -= s.bytes
			delete(d.sessions, k)
			d.stats.TPExpired++
		}
	}
}
