package hessian

import (
	"io"
	"reflect"
	"time"
	"unicode/utf8"
)

// Decoder parses Hessian 2.0 payloads. Every wire-driven index, length and
// slice operation is bounds-checked before use, so malformed input produces an
// error instead of a panic.
//
// A Decoder is not safe for concurrent use; use one per goroutine.
type Decoder struct {
	data []byte
	pos  int
	cfg  Config

	refs    []any
	open    []bool
	classes []classDef
	depth   int
}

type classDef struct {
	name   string
	fields []string
}

// NewDecoder builds a Decoder over data using safe default limits.
func NewDecoder(data []byte) *Decoder {
	return &Decoder{data: data, cfg: Config{}.withDefaults()}
}

// NewDecoderWithConfig builds a Decoder with explicit policy.
func NewDecoderWithConfig(data []byte, cfg Config) *Decoder {
	return &Decoder{data: data, cfg: cfg.withDefaults()}
}

// NewStreamDecoder reads r to completion and decodes it. It is a convenience
// wrapper for gateways that receive io.Reader payloads.
func NewStreamDecoder(r io.Reader, cfg Config) (*Decoder, error) {
	data, err := io.ReadAll(r)
	if err != nil {
		return nil, err
	}
	return NewDecoderWithConfig(data, cfg), nil
}

// Reset restores the Decoder to decode a new payload, retaining limits and
// scratch capacity.
func (d *Decoder) Reset(data []byte) {
	d.data = data
	d.pos = 0
	d.refs = d.refs[:0]
	d.open = d.open[:0]
	d.classes = d.classes[:0]
	d.depth = 0
}

// Unmarshal decodes a single Hessian 2.0 value with default limits.
func Unmarshal(data []byte) (any, error) {
	dec := NewDecoder(data)
	return dec.Decode()
}

// Decode reads one top-level value and, unless AllowTrailing is set, verifies
// the payload is fully consumed. It is implemented on top of the compact
// DecodeValues fast path, so both entry points share identical bounds, depth,
// reference and cycle semantics.
func (d *Decoder) Decode() (v any, err error) {
	// Last-resort guard: all known malformed inputs are handled explicitly,
	// but a recovered runtime fault becomes a regular error rather than
	// tearing down the gateway goroutine.
	defer func() {
		if r := recover(); r != nil {
			err = decodeRecover(r)
		}
	}()
	// Registered Go types require the reflect-based path.
	if len(d.cfg.Types) != 0 {
		v, err = d.readValue()
		if err != nil {
			return nil, err
		}
		if !d.cfg.AllowTrailing && d.pos != len(d.data) {
			return nil, ErrTrailingData
		}
		return v, nil
	}
	fv, err := d.DecodeValues()
	if err != nil {
		return nil, err
	}
	return fv.Interface(), nil
}

func decodeRecover(r any) error {
	if e, ok := r.(error); ok {
		return e
	}
	return ErrInvalidTag
}

func (d *Decoder) need(n int) error {
	if n < 0 || d.pos > len(d.data)-n {
		return ErrTruncated
	}
	return nil
}

func (d *Decoder) readTag() (byte, error) {
	if d.pos >= len(d.data) {
		return 0, ErrTruncated
	}
	t := d.data[d.pos]
	d.pos++
	return t, nil
}

// peekTag inspects the next octet without consuming it.
func (d *Decoder) peekTag() (byte, bool) {
	if d.pos >= len(d.data) {
		return 0, false
	}
	return d.data[d.pos], true
}

func (d *Decoder) readUint16() (int, error) {
	if err := d.need(2); err != nil {
		return 0, err
	}
	v := int(d.data[d.pos])<<8 | int(d.data[d.pos+1])
	d.pos += 2
	return v, nil
}

func (d *Decoder) readInt() (int32, error) {
	t, err := d.readTag()
	if err != nil {
		return 0, err
	}
	return d.readIntAfter(t)
}

func (d *Decoder) readIntAfter(t byte) (int32, error) {
	switch {
	case t >= int1Base && t <= int1Max:
		return int32(t) - 0x90, nil
	case t >= int2Base && t <= int2Max:
		if err := d.need(1); err != nil {
			return 0, err
		}
		b := d.data[d.pos]
		d.pos++
		return int32(int16(t-int2Base)<<8|int16(b)) - 0x800, nil
	case t >= int3Base && t <= int3Max:
		if err := d.need(2); err != nil {
			return 0, err
		}
		v := int32(t-int3Base)<<16 | int32(d.data[d.pos])<<8 | int32(d.data[d.pos+1])
		d.pos += 2
		return v - 0x40000, nil
	case t == tagInt:
		if err := d.need(4); err != nil {
			return 0, err
		}
		v := int32(d.data[d.pos])<<24 | int32(d.data[d.pos+1])<<16 |
			int32(d.data[d.pos+2])<<8 | int32(d.data[d.pos+3])
		d.pos += 4
		return v, nil
	default:
		return 0, ErrInvalidTag
	}
}

func (d *Decoder) readLongAfter(t byte) (int64, error) {
	switch {
	case t >= long1Base && t <= long1Max:
		return int64(t) - 0xe0, nil
	case t >= long2Base && t <= long2Max:
		if err := d.need(1); err != nil {
			return 0, err
		}
		b := d.data[d.pos]
		d.pos++
		return int64(int16(t-long2Base)<<8|int16(b)) - 0x800, nil
	case t >= long3Base && t <= long3Max:
		if err := d.need(2); err != nil {
			return 0, err
		}
		v := int64(int32(t-long3Base)<<16|int32(d.data[d.pos])<<8|int32(d.data[d.pos+1])) - 0x40000
		d.pos += 2
		return v, nil
	case t == tagLongInt:
		v, err := d.readRawInt32()
		return int64(v), err
	case t == tagLong:
		if err := d.need(8); err != nil {
			return 0, err
		}
		var v int64
		for i := 0; i < 8; i++ {
			v = v<<8 | int64(d.data[d.pos+i])
		}
		d.pos += 8
		return v, nil
	default:
		return 0, ErrInvalidTag
	}
}

func (d *Decoder) readRawInt32() (int32, error) {
	if err := d.need(4); err != nil {
		return 0, err
	}
	v := int32(d.data[d.pos])<<24 | int32(d.data[d.pos+1])<<16 |
		int32(d.data[d.pos+2])<<8 | int32(d.data[d.pos+3])
	d.pos += 4
	return v, nil
}

func (d *Decoder) readDoubleAfter(t byte) (float64, error) {
	switch t {
	case 0x5b:
		return 0, nil
	case 0x5c:
		return 1, nil
	case tagDoubleByte:
		if err := d.need(1); err != nil {
			return 0, err
		}
		v := int8(d.data[d.pos])
		d.pos++
		return float64(v), nil
	case tagDoubleShort:
		if err := d.need(2); err != nil {
			return 0, err
		}
		v := int16(d.data[d.pos])<<8 | int16(d.data[d.pos+1])
		d.pos += 2
		return float64(v), nil
	case tagDoubleFloat:
		if err := d.need(4); err != nil {
			return 0, err
		}
		bits := uint32(d.data[d.pos])<<24 | uint32(d.data[d.pos+1])<<16 |
			uint32(d.data[d.pos+2])<<8 | uint32(d.data[d.pos+3])
		d.pos += 4
		return float64(float32FromBits(bits)), nil
	case tagDouble:
		if err := d.need(8); err != nil {
			return 0, err
		}
		var bits uint64
		for i := 0; i < 8; i++ {
			bits = bits<<8 | uint64(d.data[d.pos+i])
		}
		d.pos += 8
		return float64FromBits(bits), nil
	default:
		return 0, ErrInvalidTag
	}
}

func (d *Decoder) readDateAfter(t byte) (time.Time, error) {
	switch t {
	case tagDateMinutes:
		v, err := d.readRawInt32()
		if err != nil {
			return time.Time{}, err
		}
		return time.UnixMilli(int64(v) * 60000).UTC(), nil
	case tagDateMillis:
		if err := d.need(8); err != nil {
			return time.Time{}, err
		}
		var ms int64
		for i := 0; i < 8; i++ {
			ms = ms<<8 | int64(d.data[d.pos+i])
		}
		d.pos += 8
		return time.UnixMilli(ms).UTC(), nil
	default:
		return time.Time{}, ErrInvalidTag
	}
}

// readRuneSlice returns exactly runeCount runes worth of bytes. It validates
// UTF-8 boundaries without relying on any unsafe slicing.
func (d *Decoder) readRuneSlice(runeCount int) ([]byte, error) {
	start := d.pos
	consumed := 0
	for consumed < runeCount {
		if d.pos >= len(d.data) {
			return nil, ErrTruncated
		}
		r, size := utf8.DecodeRune(d.data[d.pos:])
		if size == 0 || (r == utf8.RuneError && size == 1) {
			return nil, ErrInvalidUTF8
		}
		if d.pos+size > len(d.data) {
			return nil, ErrTruncated
		}
		d.pos += size
		consumed++
	}
	out := d.data[start:d.pos]
	if !utf8.Valid(out) {
		return nil, ErrInvalidUTF8
	}
	return out, nil
}

func (d *Decoder) readString() (string, error) {
	t, err := d.readTag()
	if err != nil {
		return "", err
	}
	return d.readStringAfter(t)
}

func (d *Decoder) readStringAfter(t byte) (string, error) {
	var buf []byte
	var err error
	totalBytes := 0
	for {
		var runeLen int
		final := true
		switch {
		case t <= strCompactMax:
			runeLen = int(t)
			if runeLen == 0 {
				return "", nil
			}
			if err := d.need(runeLen); err != nil {
				return "", err
			}
			start := d.pos
			d.pos += runeLen
			chunk := d.data[start:d.pos]
			if !utf8.Valid(chunk) {
				return "", ErrInvalidUTF8
			}
			if buf == nil {
				return string(chunk), nil
			}
			return string(append(buf, chunk...)), nil
		case t >= strShortBase && t <= strShortMax:
			if err := d.need(1); err != nil {
				return "", err
			}
			runeLen = int(t-strShortBase)<<8 | int(d.data[d.pos])
			d.pos++
		case t == tagStringFinal:
			runeLen, err = d.readUint16()
			if err != nil {
				return "", err
			}
		case t == tagStringChunk:
			final = false
			runeLen, err = d.readUint16()
			if err != nil {
				return "", err
			}
		default:
			return "", ErrInvalidTag
		}
		if runeLen < 0 || runeLen > d.cfg.Limits.MaxCollection {
			return "", ErrBadLength
		}
		chunk, err := d.readRuneSlice(runeLen)
		if err != nil {
			return "", err
		}
		totalBytes += len(chunk)
		if totalBytes > d.cfg.Limits.MaxString {
			return "", ErrSizeLimit
		}
		buf = append(buf, chunk...)
		if final {
			if !utf8.Valid(buf) {
				return "", ErrInvalidUTF8
			}
			return string(buf), nil
		}
		t, err = d.readTag()
		if err != nil {
			return "", err
		}
	}
}

func (d *Decoder) readBinaryAfter(t byte) ([]byte, error) {
	var out []byte
	var err error
	for {
		var byteLen int
		final := true
		switch {
		case t >= binCompactBase && t <= 0x2f:
			byteLen = int(t - binCompactBase)
			if err := d.need(byteLen); err != nil {
				return nil, err
			}
			chunk := d.data[d.pos : d.pos+byteLen]
			d.pos += byteLen
			if out == nil {
				cp := make([]byte, byteLen)
				copy(cp, chunk)
				return cp, nil
			}
			return append(out, chunk...), nil
		case t >= binShortBase && t <= binShortMax:
			if err := d.need(1); err != nil {
				return nil, err
			}
			byteLen = int(t-binShortBase)<<8 | int(d.data[d.pos])
			d.pos++
		case t == tagBinaryFinal:
			byteLen, err = d.readUint16()
			if err != nil {
				return nil, err
			}
		case t == tagBinaryChunk:
			final = false
			byteLen, err = d.readUint16()
			if err != nil {
				return nil, err
			}
		default:
			return nil, ErrInvalidTag
		}
		if byteLen < 0 || byteLen > d.cfg.Limits.MaxCollection {
			return nil, ErrBadLength
		}
		if len(out)+byteLen > d.cfg.Limits.MaxBinary {
			return nil, ErrSizeLimit
		}
		if err := d.need(byteLen); err != nil {
			return nil, err
		}
		out = append(out, d.data[d.pos:d.pos+byteLen]...)
		d.pos += byteLen
		if final {
			return out, nil
		}
		t, err = d.readTag()
		if err != nil {
			return nil, err
		}
	}
}

func (d *Decoder) enterDepth() error {
	d.depth++
	if d.depth > d.cfg.Limits.MaxDepth {
		return ErrDepthExceeded
	}
	return nil
}

func (d *Decoder) leaveDepth() { d.depth-- }

// addRef allocates a reference slot for an already-constructed container.
func (d *Decoder) addRef(v any) error {
	if len(d.refs) >= d.cfg.Limits.MaxRefs {
		return ErrSizeLimit
	}
	d.refs = append(d.refs, v)
	d.open = append(d.open, false)
	return nil
}

// beginRef marks a newly allocated slot as actively being filled. It returns
// the slot index.
func (d *Decoder) beginRef(v any) (int, error) {
	if len(d.refs) >= d.cfg.Limits.MaxRefs {
		return -1, ErrSizeLimit
	}
	idx := len(d.refs)
	d.refs = append(d.refs, v)
	d.open = append(d.open, true)
	return idx, nil
}

func (d *Decoder) endRef(idx int) { d.open[idx] = false }

// resolveRef validates a reference index. Forward and self references are
// rejected; a reference into an open slot closes a cycle.
func (d *Decoder) resolveRef(idx int) (any, error) {
	if idx < 0 || idx >= len(d.refs) {
		return nil, ErrRefOutOfRange
	}
	if d.open[idx] {
		if d.cfg.AllowCycles {
			return d.refs[idx], nil
		}
		return nil, ErrCircularGraph
	}
	return d.refs[idx], nil
}

func (d *Decoder) readRef() (any, error) {
	id, err := d.readInt()
	if err != nil {
		return nil, err
	}
	return d.resolveRef(int(id))
}

func (d *Decoder) readClassDefBody() error {
	if len(d.classes) >= d.cfg.Limits.MaxClassDefs {
		return ErrSizeLimit
	}
	name, err := d.readString()
	if err != nil {
		return err
	}
	count32, err := d.readInt()
	if err != nil {
		return err
	}
	count := int(count32)
	if count < 0 || count > d.cfg.Limits.MaxCollection {
		return ErrBadLength
	}
	fields := make([]string, count)
	for i := 0; i < count; i++ {
		fn, err := d.readString()
		if err != nil {
			return err
		}
		fields[i] = fn
	}
	d.classes = append(d.classes, classDef{name: name, fields: fields})
	return nil
}

func (d *Decoder) readValue() (any, error) {
	d.depth++
	if d.depth > d.cfg.Limits.MaxDepth {
		d.depth--
		return nil, ErrDepthExceeded
	}
	t, err := d.readTag()
	if err != nil {
		d.depth--
		return nil, err
	}
	v, err := d.readValueAfter(t)
	d.depth--
	return v, err
}

func (d *Decoder) readValueAfter(t byte) (any, error) {
	switch {
	case t <= strCompactMax:
		return d.readCompactString(t)
	case t >= binCompactBase && t <= 0x2f:
		// Fall into binary reader with the tag already consumed.
		return d.readBinaryAfter(t)
	case t >= strShortBase && t <= strShortMax,
		t == tagStringFinal, t == tagStringChunk:
		return d.readStringAfter(t)
	case t >= binShortBase && t <= binShortMax,
		t == tagBinaryFinal, t == tagBinaryChunk:
		return d.readBinaryAfter(t)
	case t >= long3Base && t <= long3Max,
		t >= long1Base && t <= long1Max,
		t >= long2Base && t <= long2Max,
		t == tagLongInt, t == tagLong:
		return d.readLongAfter(t)
	case t >= int1Base && t <= int1Max,
		t >= int2Base && t <= int2Max,
		t >= int3Base && t <= int3Max,
		t == tagInt:
		return d.readIntAfter(t)
	}

	switch t {
	case tagTrue:
		return true, nil
	case tagFalse:
		return false, nil
	case tagNull:
		return nil, nil
	case tagDouble, tagDoubleByte, tagDoubleShort, tagDoubleFloat, 0x5b, 0x5c:
		return d.readDoubleAfter(t)
	case tagDateMillis, tagDateMinutes:
		return d.readDateAfter(t)
	case tagRef:
		return d.readRef()
	case tagClassDef:
		if err := d.readClassDefBody(); err != nil {
			return nil, err
		}
		return d.readValue()
	case tagMapUntyped, tagMapTyped:
		return d.readMap(t)
	case tagObject:
		id, err := d.readInt()
		if err != nil {
			return nil, err
		}
		return d.readObject(int(id))
	case tagListFix, tagListFixT, tagListVar, tagListVarU:
		return d.readListForm(t)
	default:
		if t >= objectDirectBase && t <= objectDirectMax {
			return d.readObject(int(t - objectDirectBase))
		}
		if t >= listFixTDirect && t <= listFixTDirectMax {
			return d.readFixedList(int(t-listFixTDirect), true)
		}
		if t >= listFixDirect && t <= listFixDirectMax {
			return d.readFixedList(int(t-listFixDirect), false)
		}
		// 0x40, 0x45, 0x50 are reserved escape octets and must never appear.
		return nil, ErrInvalidTag
	}
}

func (d *Decoder) readCompactString(t byte) (string, error) {
	return d.readStringAfter(t)
}

func (d *Decoder) readObject(classID int) (any, error) {
	if classID < 0 || classID >= len(d.classes) {
		return nil, ErrClassOutOfRange
	}
	def := d.classes[classID]
	n := len(def.fields)
	if n > d.cfg.Limits.MaxCollection {
		return nil, ErrSizeLimit
	}

	if rt, ok := d.cfg.Types[def.name]; ok {
		return d.readTypedObject(rt, def)
	}

	obj := &Object{Class: def.name, Fields: make(map[string]any, n)}
	idx, err := d.beginRef(obj)
	if err != nil {
		return nil, err
	}
	for _, name := range def.fields {
		v, err := d.readValue()
		if err != nil {
			return nil, err
		}
		obj.Fields[name] = v
	}
	d.endRef(idx)
	return obj, nil
}

func (d *Decoder) readTypedObject(rt reflect.Type, def classDef) (any, error) {
	ptr := reflect.New(rt)
	idx, err := d.beginRef(ptr.Interface())
	if err != nil {
		return nil, err
	}
	rv := ptr.Elem()
	fieldByName := exportedFieldIndex(rt)
	for _, name := range def.fields {
		fv, err := d.readValue()
		if err != nil {
			return nil, err
		}
		if fi, ok := fieldByName[name]; ok {
			assignReflect(rv.Field(fi), fv)
		}
	}
	d.endRef(idx)
	return ptr.Interface(), nil
}

func exportedFieldIndex(rt reflect.Type) map[string]int {
	out := make(map[string]int, rt.NumField())
	for i := 0; i < rt.NumField(); i++ {
		f := rt.Field(i)
		if !f.IsExported() {
			continue
		}
		name := f.Name
		if tag := f.Tag.Get("hessian"); tag != "" && tag != "-" {
			if comma := indexByte(tag, ','); comma >= 0 {
				tag = tag[:comma]
			}
			if tag != "" {
				name = tag
			}
		}
		out[name] = i
	}
	return out
}

func indexByte(s string, c byte) int {
	for i := 0; i < len(s); i++ {
		if s[i] == c {
			return i
		}
	}
	return -1
}

// assignReflect best-effort assigns a decoded generic value to a struct field.
// Type mismatches leave the field at its zero value rather than panicking.
func assignReflect(dst reflect.Value, src any) {
	if src == nil || !dst.CanSet() {
		return
	}
	sv := reflect.ValueOf(src)
	if sv.Type().AssignableTo(dst.Type()) {
		dst.Set(sv)
		return
	}
	if sv.Type().ConvertibleTo(dst.Type()) {
		defer func() { _ = recover() }()
		dst.Set(sv.Convert(dst.Type()))
	}
}

func (d *Decoder) readFixedList(n int, typed bool) (any, error) {
	if n < 0 || n > d.cfg.Limits.MaxCollection {
		return nil, ErrBadLength
	}
	out := make([]any, n)
	idx, err := d.beginRef(out)
	if err != nil {
		return nil, err
	}
	for i := 0; i < n; i++ {
		v, err := d.readValue()
		if err != nil {
			return nil, err
		}
		out[i] = v
	}
	d.endRef(idx)
	return out, nil
}

// readListForm handles the four long-form list tags (U/V/W/X), whose optional
// type and length prefixes are distinguished by the next octet.
func (d *Decoder) readListForm(t byte) (any, error) {
	typed := t == tagListVar || t == tagListFixT
	if typed {
		// Optional type string: present when the next octet is a string tag.
		if nt, ok := d.peekTag(); ok && isStringTag(nt) {
			if _, err := d.readString(); err != nil {
				return nil, err
			}
		}
	}

	fixed := t == tagListFix || t == tagListFixT
	if fixed {
		n32, err := d.readInt()
		if err != nil {
			return nil, err
		}
		n := int(n32)
		if n < 0 || n > d.cfg.Limits.MaxCollection {
			return nil, ErrBadLength
		}
		return d.readFixedList(n, typed)
	}

	// Variable length: optional int length, then values until 'Z'.
	out := []any{}
	idx, err := d.beginRef(out)
	if err != nil {
		return nil, err
	}
	if nt, ok := d.peekTag(); ok && isIntTag(nt) {
		n32, err := d.readInt()
		if err != nil {
			return nil, err
		}
		n := int(n32)
		if n < 0 || n > d.cfg.Limits.MaxCollection {
			d.endRef(idx)
			return nil, ErrBadLength
		}
		if n > 0 {
			out = make([]any, 0, n)
			d.refs[idx] = out
		}
	}
	for {
		nt, ok := d.peekTag()
		if !ok {
			d.endRef(idx)
			return nil, ErrTruncated
		}
		if nt == tagEnd {
			d.pos++
			break
		}
		if len(out) >= d.cfg.Limits.MaxCollection {
			d.endRef(idx)
			return nil, ErrSizeLimit
		}
		v, err := d.readValue()
		if err != nil {
			d.endRef(idx)
			return nil, err
		}
		out = append(out, v)
		d.refs[idx] = out
	}
	d.endRef(idx)
	return out, nil
}

func (d *Decoder) readMap(t byte) (any, error) {
	if t == tagMapTyped {
		if nt, ok := d.peekTag(); ok && isStringTag(nt) {
			if _, err := d.readString(); err != nil {
				return nil, err
			}
		}
	}
	out := make(map[any]any)
	idx, err := d.beginRef(out)
	if err != nil {
		return nil, err
	}
	count := 0
	for {
		nt, ok := d.peekTag()
		if !ok {
			d.endRef(idx)
			return nil, ErrTruncated
		}
		if nt == tagEnd {
			d.pos++
			break
		}
		if count >= d.cfg.Limits.MaxCollection {
			d.endRef(idx)
			return nil, ErrSizeLimit
		}
		k, err := d.readValue()
		if err != nil {
			d.endRef(idx)
			return nil, err
		}
		v, err := d.readValue()
		if err != nil {
			d.endRef(idx)
			return nil, err
		}
		out[k] = v
		count++
	}
	d.endRef(idx)
	return out, nil
}

func isStringTag(t byte) bool {
	return t <= strCompactMax ||
		(t >= strShortBase && t <= strShortMax) ||
		t == tagStringFinal || t == tagStringChunk
}

func isIntTag(t byte) bool {
	return (t >= int1Base && t <= int1Max) ||
		(t >= int2Base && t <= int2Max) ||
		(t >= int3Base && t <= int3Max) ||
		t == tagInt
}
