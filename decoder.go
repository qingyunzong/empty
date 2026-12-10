package binlog

import (
	"encoding/binary"
	"fmt"
	"hash/crc32"
)

const (
	// DefaultMaxEventSize bounds a single frame. MySQL's default
	// max_allowed_packet is 64 MiB, so this rejects hostile size fields before
	// they can force a large allocation.
	DefaultMaxEventSize uint32 = 64 << 20
	// DefaultMaxColumns is above MySQL's hard limit for a table.
	DefaultMaxColumns = 4096
	commonHeaderSize  = 19
)

// ChecksumMode controls CRC-32 handling.
type ChecksumMode uint8

const (
	// ChecksumAuto detects CRC-32 from Format_description_event and verifies
	// every subsequent event when enabled.
	ChecksumAuto ChecksumMode = iota
	// ChecksumRequired requires a CRC-32 trailer on every event.
	ChecksumRequired
	// ChecksumDisabled still detects and strips a checksum trailer announced
	// by the FDE, but does not compute or compare the CRC.
	ChecksumDisabled
)

// Aliases used by some callers.
const (
	ChecksumNone  = ChecksumDisabled
	ChecksumForce = ChecksumRequired
)

// Options configures a Decoder.
type Options struct {
	MaxEventSize uint32
	MaxColumns   int
	ChecksumMode ChecksumMode
	// StartPosition is the byte offset of the first byte in the source binlog
	// file. It is only used when StrictPositions is true.
	StartPosition uint32
	// StrictPositions checks next_position against the inferred file offset
	// across the whole stream. The default checks only the intrinsic
	// event_size/next_position conflict.
	StrictPositions bool
}

// Option mutates Decoder options during construction.
type Option func(*Decoder)

// WithMaxEventSize sets the maximum accepted frame size.
func WithMaxEventSize(n uint32) Option {
	return func(d *Decoder) {
		if n >= commonHeaderSize {
			d.opts.MaxEventSize = n
		}
	}
}

// WithMaxColumns sets the maximum accepted table-map/rows column count.
func WithMaxColumns(n int) Option {
	return func(d *Decoder) {
		if n > 0 {
			d.opts.MaxColumns = n
		}
	}
}

// WithChecksumMode selects CRC-32 policy.
func WithChecksumMode(m ChecksumMode) Option {
	return func(d *Decoder) { d.opts.ChecksumMode = m }
}

// WithStartPosition supplies the source-file offset used by strict position
// validation.
func WithStartPosition(pos uint32) Option {
	return func(d *Decoder) {
		d.opts.StartPosition = pos
	}
}

// WithStrictPositions enables full next_position continuity checking.
func WithStrictPositions(enabled bool) Option {
	return func(d *Decoder) { d.opts.StrictPositions = enabled }
}

// Decoder is a streaming MySQL binlog v4 decoder. It is not safe for
// concurrent use. Events returned by Feed are independent of the decoder's
// internal buffer.
type Decoder struct {
	opts Options

	buf   []byte
	start int

	fde            *FormatDescriptionEvent
	tables         map[uint64]*TableMapEvent
	checksumActive bool

	offset    uint64
	events    uint64
	bytes     uint64
	posAnchor uint64
	posOffset uint64
	posKnown  bool

	fatal error
}

// NewDecoder builds a decoder with sane defaults. Options are applied in
// order.
func NewDecoder(opts ...Option) *Decoder {
	d := &Decoder{
		opts: Options{
			MaxEventSize: DefaultMaxEventSize,
			MaxColumns:   DefaultMaxColumns,
			ChecksumMode: ChecksumAuto,
		},
		tables: make(map[uint64]*TableMapEvent),
	}
	for _, opt := range opts {
		if opt != nil {
			opt(d)
		}
	}
	d.resetPosition()
	return d
}

// NewDecoderWithOptions builds a decoder from an Options value.
func NewDecoderWithOptions(opts Options) *Decoder {
	if opts.MaxEventSize < commonHeaderSize {
		opts.MaxEventSize = DefaultMaxEventSize
	}
	if opts.MaxColumns <= 0 {
		opts.MaxColumns = DefaultMaxColumns
	}
	d := &Decoder{
		opts:   opts,
		tables: make(map[uint64]*TableMapEvent),
	}
	d.resetPosition()
	return d
}

// NewStream is an alias for NewDecoder.
func NewStream(opts ...Option) *Decoder { return NewDecoder(opts...) }

// New is an alias for NewDecoder.
func New(opts ...Option) *Decoder { return NewDecoder(opts...) }

// Decode decodes a complete byte slice. Trailing bytes that do not form a
// complete event produce ErrTruncated along with any events already decoded.
func Decode(data []byte, opts ...Option) ([]Event, error) {
	d := NewDecoder(opts...)
	events, err := d.Feed(data)
	if err != nil {
		return events, err
	}
	if n := d.Buffered(); n != 0 {
		return events, fmt.Errorf("%w: %d trailing bytes", ErrTruncated, n)
	}
	return events, nil
}

// DecodeAll is an alias for Decode.
func DecodeAll(data []byte, opts ...Option) ([]Event, error) {
	return Decode(data, opts...)
}

// Options returns a copy of the active options.
func (d *Decoder) Options() Options { return d.opts }

// Buffered reports how many bytes of an incomplete frame are buffered.
func (d *Decoder) Buffered() int { return len(d.buf) - d.start }

func (d *Decoder) resetPosition() {
	if d.opts.StrictPositions && d.opts.StartPosition != 0 {
		d.posAnchor = uint64(d.opts.StartPosition)
		d.posOffset = 0
		d.posKnown = true
	} else {
		d.posKnown = false
	}
}

// Reset clears buffered bytes, table maps, format state, and counters. Options
// are retained.
func (d *Decoder) Reset() {
	d.buf = d.buf[:0]
	d.start = 0
	d.fde = nil
	d.tables = make(map[uint64]*TableMapEvent)
	d.checksumActive = false
	d.offset = 0
	d.events = 0
	d.bytes = 0
	d.fatal = nil
	d.resetPosition()
}

// Stats is a snapshot of decoder counters.
type Stats struct {
	Events uint64
	Bytes  uint64
}

// Stats returns decoder counters.
func (d *Decoder) Stats() Stats {
	return Stats{Events: d.events, Bytes: d.bytes}
}

// Feed appends chunk to the stream and returns every complete event. The
// returned events own their frame bytes and may be retained across Feed calls.
//
// At most one malformed complete event is consumed per call. Framing errors
// (event_size below 19 or above MaxEventSize) are sticky until Reset because
// the stream cannot be resynchronized without an external boundary.
func (d *Decoder) Feed(chunk []byte) ([]Event, error) {
	var events []Event
	err := d.feed(chunk, func(ev Event) error {
		events = append(events, ev)
		return nil
	})
	return events, err
}

// FeedEach decodes events and invokes fn for each one. If fn returns an error,
// decoding stops and that error is returned unchanged. Frames already handed to
// fn are consumed; remaining complete frames stay buffered for the next call.
func (d *Decoder) FeedEach(chunk []byte, fn func(Event) error) error {
	if fn == nil {
		return fmt.Errorf("binlog: nil event handler")
	}
	return d.feed(chunk, fn)
}

func (d *Decoder) feed(chunk []byte, fn func(Event) error) error {
	if d.fatal != nil {
		return d.fatal
	}
	if len(chunk) != 0 {
		d.buf = append(d.buf, chunk...)
	}
	defer d.compact()

	for {
		available := len(d.buf) - d.start
		if available < commonHeaderSize {
			return nil
		}
		h, err := parseEventHeader(d.buf[d.start:])
		if err != nil {
			// A size below 19 cannot be used to find the next frame boundary.
			d.fatal = d.wrapError(h, err)
			return d.fatal
		}
		if h.Size > d.opts.MaxEventSize {
			d.fatal = d.wrapError(h, fmt.Errorf("%w: %d exceeds limit %d",
				ErrEventSize, h.Size, d.opts.MaxEventSize))
			return d.fatal
		}
		frameOffset := d.offset
		size := int(h.Size)
		if available < size {
			return nil
		}
		if h.NextPosition != 0 && uint64(h.NextPosition) < uint64(h.Size) {
			// The frame boundary is known, so consume this frame and allow
			// the caller to continue with the next one.
			err := d.wrapErrorAt(frameOffset, h, fmt.Errorf(
				"%w: next_position=%d event_size=%d",
				ErrNextPosition, h.NextPosition, h.Size))
			d.advance(size)
			return err
		}
		if err := d.checkPosition(h); err != nil {
			d.advance(size)
			return d.wrapErrorAt(frameOffset, h, err)
		}

		frame := d.buf[d.start : d.start+size]
		raw := make([]byte, size)
		copy(raw, frame)
		// Advance before dispatch so a parser failure leaves the stream at
		// the next frame boundary.
		d.advance(size)

		ev, err := d.decodeEvent(raw, h)
		if err != nil {
			return d.wrapErrorAt(frameOffset, h, err)
		}
		d.events++
		if err := fn(ev); err != nil {
			return err
		}
	}
}

func (d *Decoder) advance(size int) {
	d.start += size
	d.offset += uint64(size)
	d.bytes += uint64(size)
}

func (d *Decoder) compact() {
	if d.start == 0 {
		return
	}
	if d.start >= len(d.buf) {
		d.buf = d.buf[:0]
		d.start = 0
		return
	}
	n := copy(d.buf, d.buf[d.start:])
	d.buf = d.buf[:n]
	d.start = 0
}

func parseEventHeader(b []byte) (EventHeader, error) {
	var h EventHeader
	if len(b) < commonHeaderSize {
		return h, fmt.Errorf("%w: have %d bytes", ErrShortHeader, len(b))
	}
	h.Timestamp = binary.LittleEndian.Uint32(b[0:4])
	h.Type = EventType(b[4])
	h.ServerID = binary.LittleEndian.Uint32(b[5:9])
	h.Size = binary.LittleEndian.Uint32(b[9:13])
	h.NextPosition = binary.LittleEndian.Uint32(b[13:17])
	h.Flags = binary.LittleEndian.Uint16(b[17:19])
	if h.Size < commonHeaderSize {
		return h, fmt.Errorf("%w: event_size %d is below %d",
			ErrEventSize, h.Size, commonHeaderSize)
	}
	return h, nil
}

func (d *Decoder) checkPosition(h EventHeader) error {
	if !d.opts.StrictPositions || h.NextPosition == 0 {
		return nil
	}
	if !d.posKnown {
		if uint64(h.NextPosition) < d.offset+uint64(h.Size) {
			return fmt.Errorf("%w: next_position=%d before frame end %d",
				ErrPositionGap, h.NextPosition, d.offset+uint64(h.Size))
		}
		d.posAnchor = uint64(h.NextPosition) - d.offset - uint64(h.Size)
		d.posOffset = 0
		d.posKnown = true
		return nil
	}
	expected := d.posAnchor + d.offset - d.posOffset + uint64(h.Size)
	if uint64(h.NextPosition) != expected {
		return fmt.Errorf("%w: next_position=%d want %d",
			ErrPositionGap, h.NextPosition, expected)
	}
	return nil
}

func (d *Decoder) wrapError(h EventHeader, err error) error {
	return d.wrapErrorAt(d.offset, h, err)
}

func (d *Decoder) wrapErrorAt(offset uint64, h EventHeader, err error) error {
	if err == nil {
		return nil
	}
	if _, ok := err.(*DecodeError); ok {
		return err
	}
	return &DecodeError{
		Offset:    int64(offset),
		EventType: h.Type,
		Size:      h.Size,
		Err:       err,
	}
}

func (d *Decoder) decodeEvent(raw []byte, h EventHeader) (Event, error) {
	base := eventBase{EventHeader: h, Raw: raw}
	switch h.Type {
	case FORMAT_DESCRIPTION_EVENT:
		ev := &FormatDescriptionEvent{eventBase: base}
		if err := d.decodeFormatDescription(ev, raw); err != nil {
			return nil, err
		}
		return ev, nil
	case TABLE_MAP_EVENT:
		body, checksum, ok, err := d.eventBody(raw)
		if err != nil {
			return nil, err
		}
		ev := &TableMapEvent{eventBase: base}
		ev.Checksum, ev.ChecksumVerified = checksum, ok
		if err := d.decodeTableMap(ev, body); err != nil {
			return nil, err
		}
		d.tables[ev.TableID] = ev
		return ev, nil
	case WRITE_ROWS_EVENT_V1, UPDATE_ROWS_EVENT_V1, DELETE_ROWS_EVENT_V1,
		WRITE_ROWS_EVENT_V2, UPDATE_ROWS_EVENT_V2, DELETE_ROWS_EVENT_V2:
		body, checksum, ok, err := d.eventBody(raw)
		if err != nil {
			return nil, err
		}
		ev := &RowsEvent{eventBase: base, Version: RowsV1}
		if h.Type == WRITE_ROWS_EVENT_V2 || h.Type == UPDATE_ROWS_EVENT_V2 ||
			h.Type == DELETE_ROWS_EVENT_V2 {
			ev.Version = RowsV2
		}
		switch h.Type {
		case WRITE_ROWS_EVENT_V1, WRITE_ROWS_EVENT_V2:
			ev.Kind = RowsWrite
		case UPDATE_ROWS_EVENT_V1, UPDATE_ROWS_EVENT_V2:
			ev.Kind = RowsUpdate
		default:
			ev.Kind = RowsDelete
		}
		ev.Checksum, ev.ChecksumVerified = checksum, ok
		if err := d.decodeRows(ev, body); err != nil {
			return nil, err
		}
		return ev, nil
	case QUERY_EVENT:
		body, checksum, ok, err := d.eventBody(raw)
		if err != nil {
			return nil, err
		}
		ev := &QueryEvent{eventBase: base}
		ev.Checksum, ev.ChecksumVerified = checksum, ok
		if err := d.decodeQuery(ev, body); err != nil {
			return nil, err
		}
		return ev, nil
	case ROTATE_EVENT:
		body, checksum, ok, err := d.eventBody(raw)
		if err != nil {
			return nil, err
		}
		ev := &RotateEvent{eventBase: base}
		ev.Checksum, ev.ChecksumVerified = checksum, ok
		if err := d.decodeRotate(ev, body); err != nil {
			return nil, err
		}
		d.tables = make(map[uint64]*TableMapEvent)
		if d.opts.StrictPositions && ev.Position != 0 {
			d.posAnchor = ev.Position
			d.posOffset = d.offset
			d.posKnown = true
		}
		return ev, nil
	case XID_EVENT:
		body, checksum, ok, err := d.eventBody(raw)
		if err != nil {
			return nil, err
		}
		ev := &XIDEvent{eventBase: base}
		ev.Checksum, ev.ChecksumVerified = checksum, ok
		if len(body) < 8 {
			return nil, fmt.Errorf("%w: XID body is %d bytes", ErrTruncated, len(body))
		}
		ev.XID = binary.LittleEndian.Uint64(body[:8])
		return ev, nil
	case INTVAR_EVENT:
		body, checksum, ok, err := d.eventBody(raw)
		if err != nil {
			return nil, err
		}
		ev := &IntvarEvent{eventBase: base}
		ev.Checksum, ev.ChecksumVerified = checksum, ok
		if len(body) < 9 {
			return nil, fmt.Errorf("%w: INTVAR body is %d bytes", ErrTruncated, len(body))
		}
		ev.VariableType = body[0]
		ev.Value = binary.LittleEndian.Uint64(body[1:9])
		return ev, nil
	default:
		body, checksum, ok, err := d.eventBody(raw)
		if err != nil {
			return nil, err
		}
		ev := &GenericEvent{eventBase: base, Body: body}
		ev.Checksum, ev.ChecksumVerified = checksum, ok
		return ev, nil
	}
}

// eventBody strips a verified CRC-32 trailer when one is active.
func (d *Decoder) eventBody(raw []byte) (body []byte, checksum uint32, verified bool, err error) {
	active := d.checksumActive
	if d.opts.ChecksumMode == ChecksumRequired {
		active = true
	}
	if !active {
		return raw[commonHeaderSize:], 0, false, nil
	}
	if len(raw) < commonHeaderSize+4 {
		return nil, 0, false, fmt.Errorf("%w: frame too short for CRC-32", ErrChecksumMissing)
	}
	want := binary.LittleEndian.Uint32(raw[len(raw)-4:])
	if d.opts.ChecksumMode == ChecksumDisabled {
		return raw[commonHeaderSize : len(raw)-4], want, false, nil
	}
	got := crc32.ChecksumIEEE(raw[:len(raw)-4])
	if want != got {
		return nil, 0, false, fmt.Errorf("%w: stored=%08x computed=%08x",
			ErrChecksum, want, got)
	}
	return raw[commonHeaderSize : len(raw)-4], want, true, nil
}

func (d *Decoder) postHeaderLength(t EventType) (int, error) {
	if d.fde != nil {
		idx := int(t) - 1
		if idx < 0 || idx >= len(d.fde.PostHeaderLengths) {
			return 0, fmt.Errorf("%w: type %s index %d, table has %d entries",
				ErrPostHeaderTable, t, idx, len(d.fde.PostHeaderLengths))
		}
		return int(d.fde.PostHeaderLengths[idx]), nil
	}
	switch t {
	case QUERY_EVENT:
		return 13, nil
	case ROTATE_EVENT:
		return 8, nil
	case TABLE_MAP_EVENT:
		return 8, nil
	case WRITE_ROWS_EVENT_V1, UPDATE_ROWS_EVENT_V1, DELETE_ROWS_EVENT_V1:
		return 8, nil
	case WRITE_ROWS_EVENT_V2, UPDATE_ROWS_EVENT_V2, DELETE_ROWS_EVENT_V2:
		return 10, nil
	default:
		return 0, nil
	}
}
