package afdx

import (
	"encoding/binary"
	"fmt"
	"sync"
)

// Config controls decoder limits and sequence semantics.
type Config struct {
	// MaxMemory is the maximum number of persistent decoder-owned bytes.
	// The default is DefaultMaxMemory (4 MiB).
	MaxMemory int

	// MaxPayloadSize rejects declared payload lengths above this value.
	MaxPayloadSize int

	// MaxVLID rejects virtual link identifiers above this value.
	MaxVLID uint16

	// DedupWindow is the bounded recent-sequence ring size per VL.
	DedupWindow int

	// SequencePolicy selects AFDX wrap semantics.
	SequencePolicy SequencePolicy

	// StrictSequence rejects records whose transition is an illegal wrap.
	// Ordinary gaps are still reported and the frame remains available.
	StrictSequence bool

	// Deduper optionally supplies a shared concurrency-safe redundancy table.
	Deduper *Deduper
}

// DefaultConfig returns the bounded production profile.
func DefaultConfig() Config {
	return Config{
		MaxMemory:      DefaultMaxMemory,
		MaxPayloadSize: DefaultMaxPayloadSize,
		MaxVLID:        0xffff,
		DedupWindow:    DefaultDedupWindow,
		SequencePolicy: SequenceAFDX,
		StrictSequence: true,
	}
}

// Option configures a StreamDecoder.
type Option func(*Config)

// WithMaxMemory sets the persistent memory budget in bytes.
func WithMaxMemory(bytes int) Option {
	return func(c *Config) { c.MaxMemory = bytes }
}

// WithMaxPayload sets the maximum accepted payload length.
func WithMaxPayload(length int) Option {
	return func(c *Config) { c.MaxPayloadSize = length }
}

// WithMaxVLID sets the maximum accepted virtual link identifier.
func WithMaxVLID(id uint16) Option {
	return func(c *Config) { c.MaxVLID = id }
}

// WithDedupWindow sets the per-VL recent sequence ring capacity.
func WithDedupWindow(size int) Option {
	return func(c *Config) { c.DedupWindow = size }
}

// WithSequencePolicy sets the sequence wrap interpretation.
func WithSequencePolicy(policy SequencePolicy) Option {
	return func(c *Config) { c.SequencePolicy = policy }
}

// WithStrictSequence enables or disables rejection of illegal wrap states.
func WithStrictSequence(strict bool) Option {
	return func(c *Config) { c.StrictSequence = strict }
}

// WithDeduper supplies an existing, possibly shared, redundancy table.
func WithDeduper(deduper *Deduper) Option {
	return func(c *Config) { c.Deduper = deduper }
}

func (c Config) validate() error {
	if c.MaxMemory <= 0 {
		return fmt.Errorf("%w: MaxMemory must be positive", ErrInvalidConfig)
	}
	if c.MaxPayloadSize < 0 || c.MaxPayloadSize > 0xffff {
		return fmt.Errorf("%w: MaxPayloadSize must be in [0,65535]", ErrInvalidConfig)
	}
	if c.DedupWindow < 1 || c.DedupWindow > 256 {
		return fmt.Errorf("%w: DedupWindow must be in [1,256]", ErrInvalidConfig)
	}
	if !c.SequencePolicy.Valid() {
		return fmt.Errorf("%w: unknown sequence policy", ErrInvalidConfig)
	}

	tableEntries := int(c.MaxVLID) + 1
	// Ring bytes plus compact vlMeta bytes plus one maximum pending record
	// and a small allocation slack.
	required := tableEntries*(c.DedupWindow+6) + HeaderSize + c.MaxPayloadSize + 64
	if required > c.MaxMemory {
		return fmt.Errorf("%w: decoder requires about %d persistent bytes but MaxMemory is %d",
			ErrMemoryLimit, required, c.MaxMemory)
	}
	return nil
}

// Stats contains cumulative decoder counters.
type Stats struct {
	InputBytes        int64
	Records           int64
	Frames            int64
	Duplicates        int64
	SequenceAnomalies int64
	Errors            int64
}

// Record is one decoded frame or one stable rejection event.
type Record struct {
	// Offset is the absolute byte offset of the record candidate in the
	// continuous input stream.
	Offset int64
	// Frame is present for structurally complete records, including records
	// rejected by stateful sequence validation.
	Frame *Frame
	// Dedup is the redundancy decision for a structurally complete record.
	Dedup DedupDecision
	// Sequence is the wrap-aware sequence classification.
	Sequence SequenceResult
	// Err is non-nil when the record was rejected.
	Err *DecodeError
}

// AcceptedFrame reports whether the record is a structurally valid,
// sequence-accepted, non-duplicate frame.
func (r *Record) AcceptedFrame() (*Frame, bool) {
	if r == nil || r.Err != nil || r.Frame == nil || !r.Dedup.Accepted {
		return nil, false
	}
	return r.Frame, true
}

// StreamDecoder is a chunk-boundary-independent streaming parser.
//
// Feed may be called with arbitrary byte slices, including one byte at a
// time. The concatenation of all Feed inputs followed by Flush defines the
// logical continuous stream; output offsets and decisions do not depend on
// chunk boundaries.
//
// A single StreamDecoder serializes access with its mutex and may be used
// concurrently, but byte ordering across concurrent Feed calls is determined
// by lock acquisition. For independent VL streams, use one decoder per
// stream and optionally share a Deduper for dual-network merging.
type StreamDecoder struct {
	mu         sync.Mutex
	cfg        Config
	dedup      *Deduper
	pending    []byte
	baseOffset int64
	resyncing  bool
	flushed    bool
	stats      Stats
}

// NewStreamDecoder creates a bounded streaming decoder from options.
func NewStreamDecoder(opts ...Option) (*StreamDecoder, error) {
	cfg := DefaultConfig()
	for _, option := range opts {
		option(&cfg)
	}

	if cfg.Deduper != nil {
		cfg.DedupWindow = cfg.Deduper.WindowSize()
		if cfg.MaxVLID > cfg.Deduper.MaxVLID() {
			cfg.MaxVLID = cfg.Deduper.MaxVLID()
		}
		cfg.Deduper.SetPolicy(cfg.SequencePolicy)
	}
	if err := cfg.validate(); err != nil {
		return nil, err
	}

	deduper := cfg.Deduper
	if deduper == nil {
		var err error
		deduper, err = NewDeduperWithPolicy(cfg.DedupWindow, cfg.MaxVLID, cfg.SequencePolicy)
		if err != nil {
			return nil, err
		}
	}

	persistent := deduper.MemoryUsage() + HeaderSize + cfg.MaxPayloadSize
	if persistent > cfg.MaxMemory {
		return nil, fmt.Errorf("%w: fixed state requires %d bytes, limit %d",
			ErrMemoryLimit, persistent, cfg.MaxMemory)
	}

	return &StreamDecoder{cfg: cfg, dedup: deduper}, nil
}

// Config returns the active configuration.
func (d *StreamDecoder) Config() Config {
	d.mu.Lock()
	defer d.mu.Unlock()
	return d.cfg
}

// Stats returns a copy of cumulative counters.
func (d *StreamDecoder) Stats() Stats {
	d.mu.Lock()
	defer d.mu.Unlock()
	return d.stats
}

// MemoryUsage returns conservative persistent bytes owned by this decoder,
// including the fixed dedup table and retained partial-frame buffer capacity.
// Returned Frame payloads are owned by callers and are not retained here.
func (d *StreamDecoder) MemoryUsage() int {
	d.mu.Lock()
	defer d.mu.Unlock()
	return d.dedup.MemoryUsage() + cap(d.pending)
}

// MemoryLimit returns the configured persistent memory budget.
func (d *StreamDecoder) MemoryLimit() int {
	d.mu.Lock()
	defer d.mu.Unlock()
	return d.cfg.MaxMemory
}

// Reset clears parsing and state history while retaining bounded allocations.
// It also resets a private or supplied Deduper; do not call it on a decoder
// whose Deduper is shared with another active decoder.
func (d *StreamDecoder) Reset() {
	d.mu.Lock()
	defer d.mu.Unlock()
	d.pending = nil
	d.baseOffset = 0
	d.resyncing = false
	d.flushed = false
	d.stats = Stats{}
	d.dedup.Reset()
}

// Feed consumes one arbitrary chunk and returns all records that became
// complete or finalizable in this call.
func (d *StreamDecoder) Feed(chunk []byte) []*Record {
	if len(chunk) == 0 {
		return nil
	}

	d.mu.Lock()
	defer d.mu.Unlock()
	if d.flushed {
		return nil
	}

	d.stats.InputBytes += int64(len(chunk))

	var buffer []byte
	if len(d.pending) == 0 {
		buffer = chunk
	} else {
		d.pending = append(d.pending, chunk...)
		buffer = d.pending
	}

	records, consumed := d.parse(buffer, d.baseOffset, false)
	d.stats.Records += int64(len(records))

	if len(d.pending) == 0 {
		d.baseOffset += int64(consumed)
		if consumed < len(chunk) {
			leftover := chunk[consumed:]
			d.pending = append(make([]byte, 0, len(leftover)), leftover...)
		} else {
			d.pending = nil
		}
	} else {
		d.pending = d.pending[consumed:]
		d.baseOffset += int64(consumed)
		if cap(d.pending) > d.maxPendingCapacity() {
			compacted := make([]byte, len(d.pending))
			copy(compacted, d.pending)
			d.pending = compacted
		}
	}
	return records
}

// Flush finalizes the stream and emits a truncated-frame rejection for any
// incomplete record at the end. It is safe to call once after all Feed calls.
func (d *StreamDecoder) Flush() []*Record {
	d.mu.Lock()
	defer d.mu.Unlock()
	if d.flushed {
		return nil
	}
	d.flushed = true
	if len(d.pending) == 0 {
		return nil
	}

	records, consumed := d.parse(d.pending, d.baseOffset, true)
	d.stats.Records += int64(len(records))
	d.pending = d.pending[consumed:]
	d.baseOffset += int64(consumed)
	if len(d.pending) == 0 {
		d.pending = nil
	}
	return records
}

func (d *StreamDecoder) maxPendingCapacity() int {
	return HeaderSize + d.cfg.MaxPayloadSize
}

func (d *StreamDecoder) parse(buffer []byte, baseOffset int64, eof bool) ([]*Record, int) {
	records := make([]*Record, 0)
	pos := 0

	for pos < len(buffer) {
		candidateStart := pos
		offset := baseOffset + int64(candidateStart)

		if d.resyncing {
			relative := indexMagic(buffer[pos:])
			if relative < 0 {
				// Keep at most the three trailing bytes that could be a
				// prefix of Magic crossing the next chunk boundary.
				keep := MagicSize() - 1
				remaining := len(buffer) - pos
				if remaining > keep {
					pos = len(buffer) - keep
				} else {
					pos = len(buffer)
				}
				if eof {
					d.resyncing = false
				}
				break
			}
			pos += relative
			d.resyncing = false
			continue
		}

		if len(buffer)-pos < MagicSize() {
			if eof {
				records = append(records, d.truncatedRecord(offset, 0, 0, 0, len(buffer)-pos,
					fmt.Errorf("%w: partial link prefix at end of stream", ErrTruncated)))
			}
			break
		}

		if !hasMagicAt(buffer, pos) {
			got := append([]byte(nil), buffer[pos:pos+MagicSize()]...)
			records = append(records, &Record{
				Offset: offset,
				Err: &DecodeError{
					Kind:   KindBadPrefix,
					Offset: offset,
					Cause: fmt.Errorf("%w: expected %q at byte %d, got %02x",
						ErrBadPrefix, MagicString, offset, got),
				},
			})
			d.stats.Errors++
			d.resyncing = true
			continue
		}

		if len(buffer)-pos < HeaderSize {
			if eof {
				records = append(records, d.truncatedRecord(offset, 0, 0, 0, len(buffer)-pos,
					fmt.Errorf("%w: fixed header requires %d bytes, have %d",
						ErrTruncated, HeaderSize, len(buffer)-pos)))
			}
			break
		}

		header := buffer[pos : pos+HeaderSize]
		version := header[4]
		flags := header[5]
		vlid := binary.BigEndian.Uint16(header[6:8])
		sequence := header[8]
		channel := Channel(header[9])
		payloadLength := int(binary.BigEndian.Uint16(header[10:12]))

		if version != ProtocolVersion {
			records = append(records, d.rejectHeader(offset, KindUnsupportedVersion,
				fmt.Errorf("%w: version=%d", ErrUnsupportedVersion, version), vlid, sequence, payloadLength))
			d.resyncing = true
			pos += MagicSize()
			continue
		}
		if flags != 0 {
			records = append(records, d.rejectHeader(offset, KindUnsupportedFlags,
				fmt.Errorf("%w: flags=0x%02x", ErrUnsupportedFlags, flags), vlid, sequence, payloadLength))
			d.resyncing = true
			pos += MagicSize()
			continue
		}
		if payloadLength > d.cfg.MaxPayloadSize {
			records = append(records, d.rejectHeader(offset, KindLengthOutOfRange,
				fmt.Errorf("%w: payload length %d exceeds configured maximum %d",
					ErrLengthOutOfRange, payloadLength, d.cfg.MaxPayloadSize),
				vlid, sequence, payloadLength))
			d.resyncing = true
			pos += MagicSize()
			continue
		}

		frameSize := HeaderSize + payloadLength
		if len(buffer)-pos < frameSize {
			if eof {
				records = append(records, d.truncatedRecord(offset, vlid, sequence,
					payloadLength, len(buffer)-pos,
					fmt.Errorf("%w: declared record size %d exceeds available %d",
						ErrTruncated, frameSize, len(buffer)-pos)))
			}
			break
		}

		if vlid > d.cfg.MaxVLID {
			records = append(records, d.rejectHeader(offset, KindVLIDOutOfRange,
				fmt.Errorf("%w: VLID %d exceeds configured maximum %d",
					ErrVLIDOutOfRange, vlid, d.cfg.MaxVLID),
				vlid, sequence, payloadLength))
			pos += frameSize
			continue
		}
		if !channel.Valid() {
			records = append(records, d.rejectHeader(offset, KindInvalidChannel,
				fmt.Errorf("%w: channel=%d", ErrInvalidChannel, byte(channel)),
				vlid, sequence, payloadLength))
			pos += frameSize
			continue
		}

		payload := make([]byte, payloadLength)
		copy(payload, buffer[pos+HeaderSize:pos+frameSize])
		frame := &Frame{
			VLID:     vlid,
			Sequence: sequence,
			Channel:  channel,
			Payload:  payload,
		}

		dedup, sequenceResult := d.dedup.Accept(frame)
		record := &Record{
			Offset:   offset,
			Frame:    frame,
			Dedup:    dedup,
			Sequence: sequenceResult,
		}

		if d.cfg.StrictSequence && !sequenceResult.Valid &&
			sequenceResult.Status == SequenceIllegalWrap {
			record.Err = &DecodeError{
				Kind:           KindIllegalSequence,
				Offset:         offset,
				Cause:          fmt.Errorf("%w: %s", ErrIllegalSequence, sequenceResult.Message),
				VLID:           vlid,
				Sequence:       sequence,
				DeclaredLength: payloadLength,
			}
			d.stats.Errors++
		} else {
			d.stats.Frames++
			if !dedup.Accepted {
				d.stats.Duplicates++
			}
			if sequenceResult.Status == SequenceGap ||
				sequenceResult.Status == SequenceIllegalWrap {
				d.stats.SequenceAnomalies++
			}
		}

		records = append(records, record)
		pos += frameSize
	}

	return records, pos
}

func (d *StreamDecoder) rejectHeader(offset int64, kind ErrorKind, cause error,
	vlid uint16, sequence uint8, declaredLength int) *Record {
	d.stats.Errors++
	return &Record{
		Offset: offset,
		Err: &DecodeError{
			Kind:           kind,
			Offset:         offset,
			Cause:          cause,
			VLID:           vlid,
			Sequence:       sequence,
			DeclaredLength: declaredLength,
		},
	}
}

func (d *StreamDecoder) truncatedRecord(offset int64, vlid uint16, sequence uint8,
	declaredLength, available int, cause error) *Record {
	d.stats.Errors++
	return &Record{
		Offset: offset,
		Err: &DecodeError{
			Kind:           KindTruncated,
			Offset:         offset,
			Cause:          cause,
			VLID:           vlid,
			Sequence:       sequence,
			DeclaredLength: declaredLength,
			Available:      available,
		},
	}
}

func hasMagicAt(buffer []byte, pos int) bool {
	return len(buffer)-pos >= MagicSize() &&
		buffer[pos] == Magic[0] &&
		buffer[pos+1] == Magic[1] &&
		buffer[pos+2] == Magic[2] &&
		buffer[pos+3] == Magic[3]
}

func indexMagic(buffer []byte) int {
	for i := 0; i+MagicSize() <= len(buffer); i++ {
		if hasMagicAt(buffer, i) {
			return i
		}
	}
	return -1
}
