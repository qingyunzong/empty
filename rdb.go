// Package rdb is a bounded-memory, fragmentation-independent streaming decoder
// for Redis RDB snapshots.
//
// A Decoder accepts any io.Reader. Call Next repeatedly to receive header,
// metadata, key/value and end events. Every malformed length, truncated read,
// dangling expiry, invalid compact encoding and checksum mismatch is returned
// as a typed error; the package never deliberately panics on input bytes.
//
// Decoders contain no shared mutable state, so any number of snapshots may be
// decoded concurrently. The input buffer and per-object budgets are fixed per
// decoder.
package rdb

import (
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"math"
	"strconv"
)

const (
	opSlotInfo      = 0xf4
	opFunction2     = 0xf5
	opFunctionPreGA = 0xf6
	opModuleAux     = 0xf7
	opIdle          = 0xf8
	opFreq          = 0xf9
	opAux           = 0xfa
	opResizeDB      = 0xfb
	opExpireTimeMS  = 0xfc
	opExpireTime    = 0xfd
	opSelectDB      = 0xfe
	opEOF           = 0xff
	minRDBVersion   = 1
	maxRDBVersion   = 12
)

// Supported RDB version range.
const (
	MinSupportedVersion = minRDBVersion
	MaxSupportedVersion = maxRDBVersion
)

// IsSupportedVersion reports whether v is an RDB version this package accepts.
func IsSupportedVersion(v int) bool {
	return v >= MinSupportedVersion && v <= MaxSupportedVersion
}

// ErrExpireWithoutValue is an alias for ErrDanglingMetadata.
var ErrExpireWithoutValue = ErrDanglingMetadata

type pendingMeta struct {
	expireMs  int64
	hasExpire bool
	idle      uint64
	hasIdle   bool
	freq      uint8
	hasFreq   bool
}

func (p pendingMeta) any() bool {
	return p.hasExpire || p.hasIdle || p.hasFreq
}

// Decoder reads one RDB snapshot from an io.Reader. A Decoder is not safe for
// concurrent use, but separate Decoders are completely independent.
type Decoder struct {
	r   *streamReader
	cfg config

	version int
	db      uint64
	started bool
	done    bool
	err     error
	pending pendingMeta
}

// NewDecoder creates a streaming decoder. No read occurs until Next is called.
func NewDecoder(r io.Reader, opts ...Option) *Decoder {
	cfg := defaultConfig()
	for _, opt := range opts {
		if opt != nil {
			opt(&cfg)
		}
	}
	return &Decoder{
		r:   newStreamReader(r, cfg.bufferSize),
		cfg: cfg,
	}
}

// NewStreamDecoder is an alias for NewDecoder.
func NewStreamDecoder(r io.Reader, opts ...Option) *Decoder {
	return NewDecoder(r, opts...)
}

// Version returns the RDB version. It is zero before the header has been read.
func (d *Decoder) Version() int { return d.version }

// DB returns the currently selected database number.
func (d *Decoder) DB() uint64 { return d.db }

// Offset returns the number of bytes logically consumed by the decoder.
func (d *Decoder) Offset() int64 { return d.r.pos }

// Next returns the next event. After EventEnd, subsequent calls return io.EOF.
// Once a malformed or truncated input is detected, the same terminal error is
// returned on every later call.
func (d *Decoder) Next() (ev Event, err error) {
	if d.err != nil {
		return Event{}, d.err
	}
	if d.done {
		return Event{}, io.EOF
	}
	defer func() {
		if rec := recover(); rec != nil {
			err = parseErr(d.r.pos, "decoder", fmt.Errorf("%w: %v", ErrInternal, rec))
			d.err = err
		}
	}()
	ev, err = d.next()
	if err != nil {
		d.err = err
	}
	return ev, err
}

// NextEntry skips metadata events and returns only key/value objects. It
// returns io.EOF after the RDB end marker has been consumed.
func (d *Decoder) NextEntry() (Entry, error) {
	for {
		ev, err := d.Next()
		if err != nil {
			return Entry{}, err
		}
		switch ev.Kind {
		case EventKeyValue:
			return ev.Entry, nil
		case EventEnd:
			return Entry{}, io.EOF
		}
	}
}

func (d *Decoder) next() (Event, error) {
	if !d.started {
		return d.readHeader()
	}

	offset := d.r.pos
	op, err := d.r.readByte()
	if err != nil {
		if errors.Is(err, io.EOF) {
			return Event{}, parseErr(offset, "opcode", ErrTruncated)
		}
		return Event{}, parseErr(offset, "opcode", err)
	}

	switch op {
	case opEOF:
		if d.pending.any() {
			return Event{}, parseErr(offset, "eof", danglingError(d.pending))
		}
		if err := d.finish(); err != nil {
			return Event{}, err
		}
		return Event{Kind: EventEnd, Offset: offset, Version: d.version, Entry: Entry{DB: d.db}}, nil

	case opSelectDB:
		if d.pending.any() {
			return Event{}, parseErr(offset, "selectdb", danglingError(d.pending))
		}
		v, err := d.readPlainLength("selectdb", math.MaxUint32)
		if err != nil {
			return Event{}, parseErr(offset, "selectdb", err)
		}
		d.db = v
		return Event{Kind: EventSelectDB, Offset: offset, Version: d.version, Entry: Entry{DB: d.db}}, nil

	case opResizeDB:
		if d.pending.any() {
			return Event{}, parseErr(offset, "resizedb", danglingError(d.pending))
		}
		size, err := d.readPlainLength("resizedb/size", math.MaxUint64)
		if err != nil {
			return Event{}, parseErr(offset, "resizedb", err)
		}
		expires, err := d.readPlainLength("resizedb/expires", math.MaxUint64)
		if err != nil {
			return Event{}, parseErr(offset, "resizedb", err)
		}
		return Event{
			Kind: EventResizeDB, Offset: offset, Version: d.version, Entry: Entry{DB: d.db},
			DBSize: size, Expires: expires,
		}, nil

	case opAux:
		if d.pending.any() {
			return Event{}, parseErr(offset, "aux", danglingError(d.pending))
		}
		key, _, _, err := d.readString("aux-key", d.cfg.maxKeyBytes, nil)
		if err != nil {
			return Event{}, parseErr(offset, "aux-key", err)
		}
		value, _, _, err := d.readString("aux-value", d.cfg.maxStringBytes, nil)
		if err != nil {
			return Event{}, parseErr(offset, "aux-value", err)
		}
		return Event{
			Kind: EventAux, Offset: offset, Version: d.version, Entry: Entry{DB: d.db},
			AuxKey: key, AuxValue: value,
		}, nil

	case opExpireTimeMS:
		if d.pending.hasExpire {
			return Event{}, parseErr(offset, "expire-ms", fmt.Errorf("%w: duplicate expiry", ErrUnexpectedOpcode))
		}
		var p [8]byte
		if err := d.r.readFull(p[:]); err != nil {
			return Event{}, parseErr(offset, "expire-ms", err)
		}
		ms := int64(binary.LittleEndian.Uint64(p[:]))
		if ms < 0 {
			return Event{}, parseErr(offset, "expire-ms", fmt.Errorf("%w: negative expiry", ErrMalformedEncoding))
		}
		d.pending.expireMs = ms
		d.pending.hasExpire = true
		return d.next()

	case opExpireTime:
		if d.pending.hasExpire {
			return Event{}, parseErr(offset, "expire", fmt.Errorf("%w: duplicate expiry", ErrUnexpectedOpcode))
		}
		var p [4]byte
		if err := d.r.readFull(p[:]); err != nil {
			return Event{}, parseErr(offset, "expire", err)
		}
		sec := binary.LittleEndian.Uint32(p[:])
		d.pending.expireMs = int64(sec) * 1000
		d.pending.hasExpire = true
		return d.next()

	case opIdle:
		if d.pending.hasIdle {
			return Event{}, parseErr(offset, "idle", fmt.Errorf("%w: duplicate idle", ErrUnexpectedOpcode))
		}
		v, err := d.readPlainLength("idle", math.MaxUint64)
		if err != nil {
			return Event{}, parseErr(offset, "idle", err)
		}
		d.pending.idle, d.pending.hasIdle = v, true
		return d.next()

	case opFreq:
		if d.pending.hasFreq {
			return Event{}, parseErr(offset, "freq", fmt.Errorf("%w: duplicate frequency", ErrUnexpectedOpcode))
		}
		b, err := d.r.readByte()
		if err != nil {
			return Event{}, parseErr(offset, "freq", truncated(err))
		}
		d.pending.freq, d.pending.hasFreq = b, true
		return d.next()

	case opFunction2, opFunctionPreGA:
		if d.pending.any() {
			return Event{}, parseErr(offset, "function", danglingError(d.pending))
		}
		code, _, _, err := d.readString("function", d.cfg.maxStringBytes, nil)
		if err != nil {
			return Event{}, parseErr(offset, "function", err)
		}
		return Event{
			Kind: EventFunction, Offset: offset, Version: d.version, Entry: Entry{DB: d.db},
			Function: code,
		}, nil

	case opModuleAux:
		return Event{}, parseErr(offset, "module-aux", fmt.Errorf("%w: module auxiliary data cannot be imported", ErrUnsupportedType))
	case opSlotInfo:
		return Event{}, parseErr(offset, "slot-info", fmt.Errorf("%w: cluster slot metadata cannot be imported", ErrUnsupportedType))
	}

	// Everything else must be an object value type. Any pending expiry,
	// idle-time or frequency metadata is now consumed by exactly one object.
	if int(op) > int(TypeHashListpackEx) || op == 8 {
		return Event{}, parseErr(offset, "value-type", fmt.Errorf("%w: type byte 0x%02x", ErrUnsupportedType, op))
	}
	entry, err := d.readObject(ValueType(op))
	if err != nil {
		return Event{}, parseErr(offset, "value", err)
	}
	d.pending = pendingMeta{}
	return Event{
		Kind: EventKeyValue, Offset: offset, Version: d.version, Entry: entry,
	}, nil
}

func danglingError(p pendingMeta) error {
	switch {
	case p.hasExpire:
		return fmt.Errorf("%w: expiry is followed by a non-value opcode", ErrDanglingMetadata)
	case p.hasIdle:
		return fmt.Errorf("%w: idle-time is followed by a non-value opcode", ErrDanglingMetadata)
	default:
		return fmt.Errorf("%w: frequency is followed by a non-value opcode", ErrDanglingMetadata)
	}
}

func (d *Decoder) readHeader() (Event, error) {
	var h [9]byte
	if err := d.r.readFull(h[:]); err != nil {
		return Event{}, parseErr(0, "header", truncated(err))
	}
	if string(h[:5]) != "REDIS" {
		return Event{}, parseErr(0, "header", ErrBadMagic)
	}
	version := 0
	for _, c := range h[5:] {
		if c < '0' || c > '9' {
			return Event{}, parseErr(5, "header", fmt.Errorf("%w: version is not four decimal digits", ErrInvalidHeader))
		}
		version = version*10 + int(c-'0')
	}
	if version < minRDBVersion || version > maxRDBVersion {
		return Event{}, parseErr(5, "header", fmt.Errorf("%w: version %d (supported %d..%d)", ErrUnsupportedVersion, version, minRDBVersion, maxRDBVersion))
	}
	d.version = version
	d.started = true
	return Event{Kind: EventHeader, Offset: 0, Version: version}, nil
}

func (d *Decoder) finish() error {
	if d.version >= 5 {
		var p [8]byte
		if err := d.r.readFullNoHash(p[:]); err != nil {
			return parseErr(d.r.pos, "checksum", truncated(err))
		}
		stored := binary.LittleEndian.Uint64(p[:])
		if d.cfg.validateChecksum && stored != 0 && stored != d.r.crc {
			return parseErr(d.r.pos-8, "checksum", fmt.Errorf("%w: stored %016x, computed %016x", ErrChecksum, stored, d.r.crc))
		}
	}
	d.done = true
	if d.cfg.strictTrailing {
		if n := d.r.buffered(); n > 0 {
			return parseErr(d.r.pos, "trailing", fmt.Errorf("%w: %d bytes follow the end marker", ErrTrailingData, n))
		}
		if rem, ok := d.r.remaining(); ok && rem > 0 {
			return parseErr(d.r.pos, "trailing", fmt.Errorf("%w: %d bytes follow the end marker", ErrTrailingData, rem))
		}
	}
	return nil
}

func (d *Decoder) readObject(t ValueType) (Entry, error) {
	budget := &byteBudget{max: d.cfg.maxObjectBytes}
	key, _, _, err := d.readString("key", d.cfg.maxKeyBytes, budget)
	if err != nil {
		return Entry{}, err
	}
	e := Entry{
		DB:         d.db,
		Key:        key,
		Type:       t,
		ExpireAtMs: -1,
		Idle:       d.pending.idle,
		HasIdle:    d.pending.hasIdle,
		Freq:       d.pending.freq,
		HasFreq:    d.pending.hasFreq,
	}
	if d.pending.hasExpire {
		e.ExpireAtMs = d.pending.expireMs
		e.HasExpiration = true
	}

	switch t {
	case TypeString:
		v, integer, iv, err := d.readString("string", d.cfg.maxStringBytes, budget)
		if err != nil {
			return Entry{}, err
		}
		e.Value, e.Integer, e.IntValue = v, integer, iv

	case TypeList, TypeSet:
		n, err := d.readCount(t.String(), 1)
		if err != nil {
			return Entry{}, err
		}
		e.Values = make([][]byte, 0, int(n))
		for i := uint64(0); i < n; i++ {
			v, _, _, err := d.readString(t.String()+"/element", d.cfg.maxStringBytes, budget)
			if err != nil {
				return Entry{}, err
			}
			if err := budget.charge(sliceHeaderCost); err != nil {
				return Entry{}, err
			}
			e.Values = append(e.Values, v)
		}

	case TypeHash:
		n, err := d.readCount("hash", 2)
		if err != nil {
			return Entry{}, err
		}
		e.Hash = make([]FieldValue, 0, int(n))
		for i := uint64(0); i < n; i++ {
			f, _, _, err := d.readString("hash/field", d.cfg.maxStringBytes, budget)
			if err != nil {
				return Entry{}, err
			}
			v, _, _, err := d.readString("hash/value", d.cfg.maxStringBytes, budget)
			if err != nil {
				return Entry{}, err
			}
			if err := budget.charge(2 * sliceHeaderCost); err != nil {
				return Entry{}, err
			}
			e.Hash = append(e.Hash, FieldValue{Field: f, Value: v})
		}

	case TypeZSet, TypeZSet2:
		minBytes := uint64(3)
		if t == TypeZSet2 {
			minBytes = 9
		}
		n, err := d.readCount("zset", minBytes)
		if err != nil {
			return Entry{}, err
		}
		e.ZSet = make([]ZMember, 0, int(n))
		for i := uint64(0); i < n; i++ {
			m, _, _, err := d.readString("zset/member", d.cfg.maxStringBytes, budget)
			if err != nil {
				return Entry{}, err
			}
			var score float64
			if t == TypeZSet2 {
				score, err = d.readDouble("zset/score")
			} else {
				score, err = d.readLegacyDouble("zset/score")
			}
			if err != nil {
				return Entry{}, err
			}
			if err := budget.charge(sliceHeaderCost + 8); err != nil {
				return Entry{}, err
			}
			e.ZSet = append(e.ZSet, ZMember{Member: m, Score: score})
		}

	case TypeHashZipmap:
		payload, _, _, err := d.readString("hash-zipmap", d.cfg.maxStringBytes, budget)
		if err != nil {
			return Entry{}, err
		}
		pairs, err := zipmapPairs(payload, budget)
		if err != nil {
			return Entry{}, err
		}
		e.Hash = pairs

	case TypeListZiplist:
		payload, _, _, err := d.readString("list-ziplist", d.cfg.maxStringBytes, budget)
		if err != nil {
			return Entry{}, err
		}
		vals, err := ziplistEntries(payload, budget)
		if err != nil {
			return Entry{}, err
		}
		e.Values = vals

	case TypeSetIntset:
		payload, _, _, err := d.readString("set-intset", d.cfg.maxStringBytes, budget)
		if err != nil {
			return Entry{}, err
		}
		vals, err := intsetEntries(payload, budget)
		if err != nil {
			return Entry{}, err
		}
		e.Values = vals

	case TypeZSetZiplist, TypeZSetListpack:
		name := "zset-ziplist"
		parse := ziplistEntries
		if t == TypeZSetListpack {
			name, parse = "zset-listpack", listpackEntries
		}
		payload, _, _, err := d.readString(name, d.cfg.maxStringBytes, budget)
		if err != nil {
			return Entry{}, err
		}
		vals, err := parse(payload, budget)
		if err != nil {
			return Entry{}, err
		}
		if len(vals)%2 != 0 {
			return Entry{}, malformed("%s has odd element count %d", name, len(vals))
		}
		e.ZSet = make([]ZMember, 0, initialCap(uint64(len(vals)/2)))
		for i := 0; i < len(vals); i += 2 {
			score, err := parseScore(vals[i+1])
			if err != nil {
				return Entry{}, err
			}
			if err := budget.charge(sliceHeaderCost + 8); err != nil {
				return Entry{}, err
			}
			e.ZSet = append(e.ZSet, ZMember{Member: vals[i], Score: score})
		}

	case TypeHashZiplist, TypeHashListpack:
		name := "hash-ziplist"
		parse := ziplistEntries
		if t == TypeHashListpack {
			name, parse = "hash-listpack", listpackEntries
		}
		payload, _, _, err := d.readString(name, d.cfg.maxStringBytes, budget)
		if err != nil {
			return Entry{}, err
		}
		vals, err := parse(payload, budget)
		if err != nil {
			return Entry{}, err
		}
		if len(vals)%2 != 0 {
			return Entry{}, malformed("%s has odd element count %d", name, len(vals))
		}
		e.Hash = make([]FieldValue, 0, initialCap(uint64(len(vals)/2)))
		for i := 0; i < len(vals); i += 2 {
			if err := budget.charge(2 * sliceHeaderCost); err != nil {
				return Entry{}, err
			}
			e.Hash = append(e.Hash, FieldValue{Field: vals[i], Value: vals[i+1]})
		}

	case TypeListQuicklist, TypeListQuicklist2:
		name := "list-quicklist"
		parse := ziplistEntries
		if t == TypeListQuicklist2 {
			name, parse = "list-quicklist2", listpackEntries
		}
		nodes, err := d.readCount(name, 1)
		if err != nil {
			return Entry{}, err
		}
		for i := uint64(0); i < nodes; i++ {
			payload, _, _, err := d.readString(name+"/node", d.cfg.maxStringBytes, budget)
			if err != nil {
				return Entry{}, err
			}
			vals, err := parse(payload, budget)
			if err != nil {
				return Entry{}, err
			}
			e.Values = append(e.Values, vals...)
		}

	case TypeSetListpack:
		payload, _, _, err := d.readString("set-listpack", d.cfg.maxStringBytes, budget)
		if err != nil {
			return Entry{}, err
		}
		vals, err := listpackEntries(payload, budget)
		if err != nil {
			return Entry{}, err
		}
		e.Values = vals

	case TypeStreamListpacks, TypeStreamListpacks2, TypeStreamListpacks3:
		if err := d.readStream(&e, budget, t); err != nil {
			return Entry{}, err
		}

	case TypeHashMetadata22, TypeHashListpackEx23, TypeHashMetadata, TypeHashListpackEx:
		return Entry{}, fmt.Errorf("%w: hash field-expiration type %s", ErrUnsupportedType, t)

	case TypeModule, TypeModule2:
		return Entry{}, fmt.Errorf("%w: module value cannot be imported", ErrUnsupportedType)

	default:
		return Entry{}, fmt.Errorf("%w: type byte 0x%02x", ErrUnsupportedType, byte(t))
	}
	return e, nil
}

func initialCap(n uint64) int {
	if n > 256 {
		return 256
	}
	return int(n)
}

func (d *Decoder) readDouble(op string) (float64, error) {
	var p [8]byte
	if err := d.r.readFull(p[:]); err != nil {
		return 0, err
	}
	return math.Float64frombits(binary.LittleEndian.Uint64(p[:])), nil
}

// readLegacyDouble decodes the pre-ZSET_2 representation: a one-byte length
// followed by an ASCII float, or one of the 253/254/255 infinity/NaN markers.
func (d *Decoder) readLegacyDouble(op string) (float64, error) {
	n, err := d.r.readByte()
	if err != nil {
		return 0, truncated(err)
	}
	switch n {
	case 253:
		return math.Inf(1), nil
	case 254:
		return math.Inf(-1), nil
	case 255:
		return math.NaN(), nil
	}
	if n == 0 {
		return 0, malformed("legacy double has empty representation")
	}
	buf := make([]byte, int(n))
	if err := d.r.readFull(buf); err != nil {
		return 0, err
	}
	v, err := strconv.ParseFloat(string(buf), 64)
	if err != nil {
		return 0, malformed("legacy double %q", buf)
	}
	return v, nil
}

func (d *Decoder) readMillis(op string) (int64, error) {
	var p [8]byte
	if err := d.r.readFull(p[:]); err != nil {
		return 0, err
	}
	return int64(binary.LittleEndian.Uint64(p[:])), nil
}

func (d *Decoder) readStream(e *Entry, budget *byteBudget, t ValueType) error {
	nodes, err := d.readCount("stream/listpacks", 1)
	if err != nil {
		return err
	}
	e.Stream = make([]StreamEntry, 0, initialCap(nodes))
	for i := uint64(0); i < nodes; i++ {
		id, _, _, err := d.readString("stream/id", 64, budget)
		if err != nil {
			return err
		}
		lp, _, _, err := d.readString("stream/listpack", d.cfg.maxStringBytes, budget)
		if err != nil {
			return err
		}
		if err := validateListpack(lp); err != nil {
			return err
		}
		if err := budget.charge(2 * sliceHeaderCost); err != nil {
			return err
		}
		e.Stream = append(e.Stream, StreamEntry{ID: id, Listpack: lp})
	}

	if _, err := d.readPlainLength("stream/length", math.MaxUint64); err != nil {
		return err
	}
	if _, err := d.readPlainLength("stream/last-id-ms", math.MaxUint64); err != nil {
		return err
	}
	if _, err := d.readPlainLength("stream/last-id-seq", math.MaxUint64); err != nil {
		return err
	}

	groups, err := d.readCount("stream/groups", 1)
	if err != nil {
		return err
	}
	for g := uint64(0); g < groups; g++ {
		if _, _, _, err := d.readString("stream/group-name", d.cfg.maxKeyBytes, nil); err != nil {
			return err
		}
		if _, err := d.readPlainLength("stream/group-last-ms", math.MaxUint64); err != nil {
			return err
		}
		if _, err := d.readPlainLength("stream/group-last-seq", math.MaxUint64); err != nil {
			return err
		}
		if t >= TypeStreamListpacks2 {
			if _, err := d.readPlainLength("stream/entries-read", math.MaxUint64); err != nil {
				return err
			}
		}
		pel, err := d.readCount("stream/group-pel", 1)
		if err != nil {
			return err
		}
		for i := uint64(0); i < pel; i++ {
			if _, _, _, err := d.readString("stream/pel-id", 64, nil); err != nil {
				return err
			}
			if _, err := d.readMillis("stream/pel-time"); err != nil {
				return err
			}
			if _, err := d.readPlainLength("stream/pel-count", math.MaxUint64); err != nil {
				return err
			}
		}
		consumers, err := d.readCount("stream/consumers", 1)
		if err != nil {
			return err
		}
		for c := uint64(0); c < consumers; c++ {
			if _, _, _, err := d.readString("stream/consumer-name", d.cfg.maxKeyBytes, nil); err != nil {
				return err
			}
			if _, err := d.readMillis("stream/consumer-seen"); err != nil {
				return err
			}
			if t >= TypeStreamListpacks3 {
				if _, err := d.readMillis("stream/consumer-active"); err != nil {
					return err
				}
			}
			cpel, err := d.readCount("stream/consumer-pel", 1)
			if err != nil {
				return err
			}
			for i := uint64(0); i < cpel; i++ {
				if _, _, _, err := d.readString("stream/consumer-pel-id", 64, nil); err != nil {
					return err
				}
			}
		}
	}
	return nil
}

// Scan decodes a snapshot and invokes fn for every key/value object in file
// order. Metadata events are skipped. Returning a non-nil error from fn stops
// the scan and is returned unchanged.
func Scan(r io.Reader, fn func(Entry) error, opts ...Option) error {
	if fn == nil {
		return errors.New("rdb: nil Scan callback")
	}
	d := NewDecoder(r, opts...)
	for {
		e, err := d.NextEntry()
		if err != nil {
			if errors.Is(err, io.EOF) {
				return nil
			}
			return err
		}
		if err := fn(e); err != nil {
			return err
		}
	}
}

// Parse is an alias for Scan.
func Parse(r io.Reader, fn func(Entry) error, opts ...Option) error {
	return Scan(r, fn, opts...)
}

// Decode invokes fn for every key/value object. It is an alias for Scan.
func Decode(r io.Reader, fn func(Entry) error, opts ...Option) error {
	return Scan(r, fn, opts...)
}

// DecodeAll is a convenience for small snapshots. Prefer Scan for untrusted
// or large files because DecodeAll deliberately retains every returned Entry.
func DecodeAll(r io.Reader, opts ...Option) ([]Entry, error) {
	var out []Entry
	err := Scan(r, func(e Entry) error {
		out = append(out, e)
		return nil
	}, opts...)
	if err != nil {
		return nil, err
	}
	return out, nil
}
