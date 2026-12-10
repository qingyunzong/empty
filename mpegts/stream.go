package mpegts

import (
	"bytes"
	"errors"
	"fmt"
	"io"
)

// DefaultMaxMemoryBytes is the default decoder-owned streaming buffer ceiling.
const DefaultMaxMemoryBytes = 4 << 20

const defaultReadBufferSize = 32 << 10

// Config controls decoder buffering and optional continuity checking.
type Config struct {
	// ReadBufferSize is the reusable io.Reader chunk size. It is capped by MaxMemoryBytes.
	ReadBufferSize int
	// MaxMemoryBytes bounds decoder-owned persistent byte buffers. The default is 4 MiB.
	MaxMemoryBytes int
	// Continuity receives per-PID CC observations. A default tracker is installed when nil.
	Continuity *ContinuityTracker
}

// Option configures a Parser or Decoder.
type Option func(*Config)

// WithReadBufferSize sets the reusable read chunk size.
func WithReadBufferSize(size int) Option {
	return func(c *Config) { c.ReadBufferSize = size }
}

// WithMemoryLimit sets the hard upper bound for decoder-owned byte buffers.
func WithMemoryLimit(limit int) Option {
	return func(c *Config) { c.MaxMemoryBytes = limit }
}

// WithContinuityTracker supplies a concurrency-safe continuity tracker.
func WithContinuityTracker(tracker *ContinuityTracker) Option {
	return func(c *Config) { c.Continuity = tracker }
}

func defaultConfig() Config {
	return Config{
		ReadBufferSize: defaultReadBufferSize,
		MaxMemoryBytes: DefaultMaxMemoryBytes,
	}
}

func (c Config) normalized() Config {
	if c.MaxMemoryBytes <= 0 {
		c.MaxMemoryBytes = DefaultMaxMemoryBytes
	}
	if c.ReadBufferSize <= 0 {
		c.ReadBufferSize = defaultReadBufferSize
	}
	if c.ReadBufferSize > c.MaxMemoryBytes {
		c.ReadBufferSize = c.MaxMemoryBytes
	}
	if c.ReadBufferSize < 1 {
		c.ReadBufferSize = 1
	}
	if c.Continuity == nil {
		c.Continuity = NewContinuityTracker()
	}
	return c
}

func applyOptions(options []Option) Config {
	config := defaultConfig()
	for _, option := range options {
		if option != nil {
			option(&config)
		}
	}
	return config.normalized()
}

// EventType identifies whether a stream event is a packet or rejection.
type EventType uint8

const (
	// EventPacket contains a decoded Packet.
	EventPacket EventType = iota
	// EventRejection contains a stable Rejection.
	EventRejection
)

// Event is one ordered packet or rejection from a stream parser.
type Event struct {
	Type      EventType
	Offset    int64
	Packet    *Packet
	Rejection *Rejection
}

// Parser is a chunk-fed, deterministic MPEG-TS stream parser.
//
// A Parser is not safe for concurrent use by multiple goroutines. Use one Parser
// per stream; the supplied ContinuityTracker is safe for shared use.
type Parser struct {
	config     Config
	carry      []byte
	carryStart int64
	aligned    bool
	flushed    bool
}

// NewParser creates a chunk parser.
func NewParser(options ...Option) *Parser {
	return &Parser{config: applyOptions(options), aligned: true}
}

// Config returns the normalized configuration.
func (p *Parser) Config() Config { return p.config }

// Feed consumes one arbitrary input chunk and returns all events produced so far.
// Chunk boundaries do not affect packet boundaries or rejection offsets.
func (p *Parser) Feed(data []byte) []*Event {
	if p.flushed || len(data) == 0 {
		return nil
	}

	work := make([]byte, 0, len(p.carry)+len(data))
	work = append(work, p.carry...)
	work = append(work, data...)
	base := p.carryStart
	events := make([]*Event, 0, len(work)/PacketSize+1)

	i := 0
	for i < len(work) {
		if p.aligned {
			if len(work)-i < PacketSize {
				break
			}
			start := base + int64(i)
			frame := work[i : i+PacketSize]
			if frame[0] != SyncByte {
				rejection := newRejection(start, 0,
					fmt.Errorf("%w: 0x%02x at expected boundary", ErrSync, frame[0]))
				events = append(events, rejectionEvent(rejection))
				i += PacketSize
				p.aligned = false
				continue
			}
			packet, rejectionErr := DecodePacket(frame)
			if rejectionErr != nil {
				var rejection *Rejection
				if errors.As(rejectionErr, &rejection) {
					rejection.Offset = start
				} else {
					rejection = newRejection(start, 0, rejectionErr)
				}
				events = append(events, rejectionEvent(rejection))
				i += PacketSize
				p.aligned = false
				continue
			}
			p.appendPacket(&events, packet, start)
			i += PacketSize
			continue
		}

		relative := bytes.IndexByte(work[i:], SyncByte)
		if relative < 0 {
			i = len(work)
			break
		}
		syncIndex := i + relative
		start := base + int64(syncIndex)
		if len(work)-syncIndex < PacketSize {
			i = syncIndex
			break
		}

		frame := work[syncIndex : syncIndex+PacketSize]
		packet, decodeErr := DecodePacket(frame)
		if decodeErr != nil {
			// A speculative candidate found while resynchronizing is not itself
			// an accepted unit; the failed expected boundary already emitted.
			i = syncIndex + 1
			continue
		}

		nextSyncIndex := syncIndex + PacketSize
		if len(work) <= nextSyncIndex {
			// Retain the complete candidate until the next periodic sync byte arrives.
			i = syncIndex
			break
		}
		if work[nextSyncIndex] != SyncByte {
			i = syncIndex + 1
			continue
		}

		p.appendPacket(&events, packet, start)
		i = nextSyncIndex
		p.aligned = true
	}

	tail := work[i:]
	if len(tail) > 0 {
		p.carry = append(make([]byte, 0, len(tail)), tail...)
	} else {
		p.carry = nil
	}
	p.carryStart = base + int64(i)
	return events
}

// Flush reports a retained incomplete candidate as truncated and marks the parser complete.
func (p *Parser) Flush() []*Event {
	if p.flushed {
		return nil
	}
	p.flushed = true
	if len(p.carry) == 0 {
		return nil
	}
	offset := p.carryStart
	carry := p.carry
	p.carry = nil

	if len(carry) == PacketSize && carry[0] == SyncByte {
		packet, err := DecodePacket(carry)
		if err == nil {
			packet.Continuity = p.config.Continuity.Check(packet, offset)
			return []*Event{{Type: EventPacket, Offset: offset, Packet: packet}}
		}
		var rejection *Rejection
		if errors.As(err, &rejection) {
			rejection.Offset = offset
		} else {
			rejection = newRejection(offset, 0, err)
		}
		return []*Event{rejectionEvent(rejection)}
	}

	return []*Event{rejectionEvent(newRejection(offset, 0,
		fmt.Errorf("%w: %d byte(s) remain without a full packet", ErrTruncated, len(carry))))}
}

func (p *Parser) appendPacket(events *[]*Event, packet *Packet, offset int64) {
	packet.Continuity = p.config.Continuity.Check(packet, offset)
	*events = append(*events, &Event{
		Type:   EventPacket,
		Offset: offset,
		Packet: packet,
	})
}

func rejectionEvent(rejection *Rejection) *Event {
	return &Event{Type: EventRejection, Offset: rejection.Offset, Rejection: rejection}
}

// ChunkReader presents a sequence of byte slices as one io.Reader.
type ChunkReader struct {
	chunks [][]byte
	index  int
	offset int
}

// NewChunkReader creates a deterministic segmented reader.
func NewChunkReader(chunks [][]byte) *ChunkReader {
	return &ChunkReader{chunks: chunks}
}

// Read implements io.Reader.
func (r *ChunkReader) Read(dst []byte) (int, error) {
	for r.index < len(r.chunks) {
		chunk := r.chunks[r.index]
		if r.offset >= len(chunk) {
			r.index++
			r.offset = 0
			continue
		}
		n := copy(dst, chunk[r.offset:])
		r.offset += n
		if r.offset == len(chunk) {
			r.index++
			r.offset = 0
		}
		return n, nil
	}
	return 0, io.EOF
}

// Decoder is a pull-based streaming MPEG-TS decoder.
//
// Decoder keeps only a reusable read buffer and at most one partial candidate.
// Returned packets own their 188-byte arrays and may be retained by the caller.
type Decoder struct {
	reader  io.Reader
	parser  *Parser
	readBuf []byte
	queue   []*Event
	err     error
	flushed bool
}

// NewDecoder creates a streaming decoder.
func NewDecoder(reader io.Reader, options ...Option) *Decoder {
	config := applyOptions(options)
	return &Decoder{
		reader:  reader,
		parser:  &Parser{config: config},
		readBuf: make([]byte, config.ReadBufferSize),
	}
}

// NextEvent returns the next ordered packet or rejection event.
// It returns io.EOF after the complete stream and any final truncation rejection.
func (d *Decoder) NextEvent() (*Event, error) {
	for len(d.queue) == 0 && d.err == nil {
		n, readErr := d.reader.Read(d.readBuf)
		if n > 0 {
			d.queue = append(d.queue, d.parser.Feed(d.readBuf[:n])...)
		}
		if readErr != nil {
			if errors.Is(readErr, io.EOF) && !d.flushed {
				d.queue = append(d.queue, d.parser.Flush()...)
				d.flushed = true
			}
			d.err = readErr
		}
		if n == 0 && readErr == nil {
			continue
		}
	}

	if len(d.queue) > 0 {
		event := d.queue[0]
		d.queue = d.queue[1:]
		return event, nil
	}
	if d.err != nil {
		return nil, d.err
	}
	return nil, io.EOF
}

// Next returns the next decoded packet. A rejected unit is returned as *Rejection
// while the decoder remains ready for the following unit. io.EOF marks clean end.
func (d *Decoder) Next() (*Packet, error) {
	event, err := d.NextEvent()
	if err != nil {
		return nil, err
	}
	if event.Type == EventPacket {
		return event.Packet, nil
	}
	return nil, event.Rejection
}

// Parser exposes the underlying chunk parser, primarily for inspection.
func (d *Decoder) Parser() *Parser { return d.parser }

// Result contains all ordered events and convenience slices.
type Result struct {
	Events     []*Event
	Packets    []*Packet
	Rejections []*Rejection
}

func newResult(events []*Event) *Result {
	result := &Result{Events: events}
	for _, event := range events {
		switch event.Type {
		case EventPacket:
			result.Packets = append(result.Packets, event.Packet)
		case EventRejection:
			result.Rejections = append(result.Rejections, event.Rejection)
		}
	}
	return result
}

// Parse consumes r until EOF and returns every ordered event.
func Parse(r io.Reader, options ...Option) (*Result, error) {
	decoder := NewDecoder(r, options...)
	result := &Result{}
	for {
		event, err := decoder.NextEvent()
		if errors.Is(err, io.EOF) {
			break
		}
		if err != nil {
			return result, err
		}
		result.Events = append(result.Events, event)
		if event.Type == EventPacket {
			result.Packets = append(result.Packets, event.Packet)
		} else {
			result.Rejections = append(result.Rejections, event.Rejection)
		}
	}
	return result, nil
}

// ParseBytes decodes one complete in-memory byte slice.
func ParseBytes(data []byte, options ...Option) (*Result, error) {
	return Parse(bytes.NewReader(data), options...)
}

// ParseChunks decodes a sequence of arbitrary chunks through the same stateful parser.
// Equivalent chunkings must produce equivalent ordered events and offsets.
func ParseChunks(chunks [][]byte, options ...Option) *Result {
	parser := NewParser(options...)
	events := make([]*Event, 0)
	for _, chunk := range chunks {
		events = append(events, parser.Feed(chunk)...)
	}
	events = append(events, parser.Flush()...)
	return newResult(events)
}
