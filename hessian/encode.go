package hessian

import (
	"math"
	"reflect"
	"sort"
	"strconv"
	"strings"
	"time"
)

// Encoder serializes Go values into the Hessian 2.0 compact wire format.
//
// An Encoder is reusable but not safe for concurrent use; use one per
// goroutine (or guard access externally).
type Encoder struct {
	buf []byte

	// refs tracks identity of reference-capable values so that shared
	// pointers, slices and maps emit 'Q' references instead of duplicates.
	refs map[refKey]int
	// open tracks values currently being encoded, to reject cycles before
	// they overflow the stack.
	open map[refKey]bool

	// classCache caches the assigned class-definition id per structural
	// class, so identical struct shapes emit one 'C' definition.
	classCache map[string]int

	depth int
}

type refKind uint8

const (
	refPtr refKind = iota + 1
	refSlice
	refMap
)

type refKey struct {
	kind refKind
	ptr  uintptr
}

// NewEncoder creates an Encoder with the default growth policy.
func NewEncoder() *Encoder {
	return &Encoder{
		buf:        make([]byte, 0, 256),
		refs:       make(map[refKey]int),
		open:       make(map[refKey]bool),
		classCache: make(map[string]int),
	}
}

// Reset returns the Encoder to its initial state, retaining allocated buffers.
func (e *Encoder) Reset() {
	e.buf = e.buf[:0]
	e.refs = make(map[refKey]int)
	e.open = make(map[refKey]bool)
	e.classCache = make(map[string]int)
	e.depth = 0
}

// Bytes returns the encoded payload. Valid until the next Encode or Reset.
func (e *Encoder) Bytes() []byte { return e.buf }

// Marshal returns the Hessian 2.0 encoding of v.
func Marshal(v any) ([]byte, error) {
	e := NewEncoder()
	if err := e.Encode(v); err != nil {
		return nil, err
	}
	out := make([]byte, len(e.buf))
	copy(out, e.buf)
	return out, nil
}

// Encode writes one value to the internal buffer.
func (e *Encoder) Encode(v any) error {
	if v == nil {
		e.buf = append(e.buf, tagNull)
		return nil
	}
	return e.encodeValue(reflect.ValueOf(v))
}

var errSharedRef = &sharedRefError{}

type sharedRefError struct{}

func (*sharedRefError) Error() string { return "hessian: internal shared reference marker" }

// errSharedRef is a control-flow sentinel: when a value has already been
// emitted, track writes the 'Q' tag itself and returns this so callers skip
// re-encoding the body. Nested-value callers translate it back to nil.

func (e *Encoder) maxDepth() int { return defaultLimits().MaxDepth }

func (e *Encoder) enterDepth() error {
	e.depth++
	if e.depth > e.maxDepth() {
		return ErrDepthExceeded
	}
	return nil
}

func (e *Encoder) encodeValue(rv reflect.Value) error {
	for rv.Kind() == reflect.Interface {
		if rv.IsNil() {
			e.buf = append(e.buf, tagNull)
			return nil
		}
		rv = rv.Elem()
	}

	switch rv.Kind() {
	case reflect.Ptr:
		if rv.IsNil() {
			e.buf = append(e.buf, tagNull)
			return nil
		}
		key := refKey{refPtr, rv.Pointer()}
		if e.open[key] {
			return ErrCircularGraph
		}
		if err := e.track(key); err != nil {
			if err == errSharedRef {
				return nil
			}
			return err
		}
		err := e.encodeValue(rv.Elem())
		e.open[key] = false
		return err

	case reflect.Bool:
		if rv.Bool() {
			e.buf = append(e.buf, tagTrue)
		} else {
			e.buf = append(e.buf, tagFalse)
		}
		return nil

	case reflect.Int, reflect.Int8, reflect.Int16, reflect.Int32:
		e.writeInt32(int32(rv.Int()))
		return nil
	case reflect.Int64:
		e.writeLong(rv.Int())
		return nil
	case reflect.Uint, reflect.Uint8, reflect.Uint16, reflect.Uint32, reflect.Uint64, reflect.Uintptr:
		x := rv.Uint()
		if x <= math.MaxInt32 {
			e.writeInt32(int32(x))
		} else if x <= math.MaxInt64 {
			e.writeLong(int64(x))
		} else {
			return ErrUnsupportedValue
		}
		return nil

	case reflect.Float32, reflect.Float64:
		return e.writeDouble(rv.Float())

	case reflect.String:
		e.writeString(rv.String())
		return nil

	case reflect.Slice:
		if rv.Type().Elem().Kind() == reflect.Uint8 {
			if rv.IsNil() {
				e.buf = append(e.buf, tagNull)
			} else {
				e.writeBinary(rv.Bytes())
			}
			return nil
		}
		if rv.IsNil() {
			e.buf = append(e.buf, tagNull)
			return nil
		}
		return e.encodeList(rv, refSlice)

	case reflect.Array:
		if rv.Type().Elem().Kind() == reflect.Uint8 {
			tmp := make([]byte, rv.Len())
			reflect.Copy(reflect.ValueOf(tmp), rv)
			e.writeBinary(tmp)
			return nil
		}
		return e.encodeList(rv, 0)

	case reflect.Map:
		if rv.IsNil() {
			e.buf = append(e.buf, tagNull)
			return nil
		}
		return e.encodeMap(rv)

	case reflect.Struct:
		if t, ok := rv.Interface().(time.Time); ok {
			e.writeDate(t)
			return nil
		}
		return e.encodeStruct(rv)

	default:
		return ErrUnsupportedValue
	}
}

func (e *Encoder) track(key refKey) error {
	if id, ok := e.refs[key]; ok {
		e.buf = append(e.buf, tagRef)
		e.writeInt32(int32(id))
		_ = id
		return errSharedRef
	}
	if e.open[key] {
		return ErrCircularGraph
	}
	e.open[key] = true
	id := len(e.refs)
	e.refs[key] = id
	return nil
}

func (e *Encoder) encodeList(rv reflect.Value, kind refKind) error {
	n := rv.Len()
	key := refKey{}
	if kind != 0 {
		key = refKey{kind, rv.Pointer()}
		if e.open[key] {
			return ErrCircularGraph
		}
		if err := e.track(key); err != nil {
			if err == errSharedRef {
				return nil
			}
			return err
		}
	}
	if err := e.enterDepth(); err != nil {
		return err
	}
	defer func() { e.depth-- }()

	if n <= 7 {
		e.buf = append(e.buf, listFixDirect+byte(n))
	} else {
		e.buf = append(e.buf, tagListFix)
		e.writeInt32(int32(n))
	}
	for i := 0; i < n; i++ {
		if err := e.encodeValue(rv.Index(i)); err != nil && err != errSharedRef {
			return err
		}
	}
	if kind != 0 {
		e.open[key] = false
	}
	return nil
}

func (e *Encoder) encodeMap(rv reflect.Value) error {
	key := refKey{refMap, rv.Pointer()}
	if e.open[key] {
		return ErrCircularGraph
	}
	if err := e.track(key); err != nil {
		if err == errSharedRef {
			return nil
		}
		return err
	}
	if err := e.enterDepth(); err != nil {
		return err
	}
	defer func() { e.depth-- }()

	e.buf = append(e.buf, tagMapUntyped)
	keys := rv.MapKeys()
	sort.Slice(keys, func(i, j int) bool {
		return mapKeyLess(keys[i], keys[j])
	})
	for _, k := range keys {
		if err := e.encodeValue(k); err != nil && err != errSharedRef {
			return err
		}
		if err := e.encodeValue(rv.MapIndex(k)); err != nil && err != errSharedRef {
			return err
		}
	}
	e.buf = append(e.buf, tagEnd)
	e.open[key] = false
	return nil
}

func mapKeyLess(a, b reflect.Value) bool {
	switch a.Kind() {
	case reflect.String:
		return a.String() < b.String()
	case reflect.Bool:
		if a.Bool() == b.Bool() {
			return false
		}
		return !a.Bool()
	case reflect.Int, reflect.Int8, reflect.Int16, reflect.Int32, reflect.Int64:
		return a.Int() < b.Int()
	case reflect.Uint, reflect.Uint8, reflect.Uint16, reflect.Uint32, reflect.Uint64, reflect.Uintptr:
		return a.Uint() < b.Uint()
	case reflect.Float32, reflect.Float64:
		return a.Float() < b.Float()
	default:
		return false
	}
}

type structFieldInfo struct {
	name  string
	index int
}

func structFields(rt reflect.Type) []structFieldInfo {
	out := make([]structFieldInfo, 0, rt.NumField())
	for i := 0; i < rt.NumField(); i++ {
		f := rt.Field(i)
		if !f.IsExported() {
			continue
		}
		name := f.Name
		if tag := f.Tag.Get("hessian"); tag != "" {
			if tag == "-" {
				continue
			}
			if comma := strings.IndexByte(tag, ','); comma >= 0 {
				tag = tag[:comma]
			}
			if tag != "" {
				name = tag
			}
		}
		out = append(out, structFieldInfo{name: name, index: i})
	}
	return out
}

func fieldNames(fs []structFieldInfo) []string {
	out := make([]string, len(fs))
	for i, f := range fs {
		out[i] = f.name
	}
	return out
}

func classNameOf(rt reflect.Type) string {
	if rt.Name() == "" {
		return "anon.struct." + strconv.Itoa(int(rt.Size()))
	}
	if pkg := rt.PkgPath(); pkg != "" {
		return pkg + "." + rt.Name()
	}
	return rt.Name()
}

func (e *Encoder) encodeStruct(rv reflect.Value) error {
	rt := rv.Type()
	fields := structFields(rt)
	className := classNameOf(rt)

	classKey := className + "\x00" + strings.Join(fieldNames(fields), "\x00")
	id, ok := e.classCache[classKey]
	if !ok {
		id = len(e.classCache)
		e.buf = append(e.buf, tagClassDef)
		e.writeString(className)
		e.writeInt32(int32(len(fields)))
		for _, f := range fields {
			e.writeString(f.name)
		}
		e.classCache[classKey] = id
	}

	if id <= 15 {
		e.buf = append(e.buf, objectDirectBase+byte(id))
	} else {
		e.buf = append(e.buf, tagObject)
		e.writeInt32(int32(id))
	}
	if err := e.enterDepth(); err != nil {
		return err
	}
	defer func() { e.depth-- }()

	for _, f := range fields {
		if err := e.encodeValue(rv.Field(f.index)); err != nil && err != errSharedRef {
			return err
		}
	}
	return nil
}

func (e *Encoder) writeInt32(v int32) {
	switch {
	case v >= -16 && v <= 47:
		e.buf = append(e.buf, byte(int(v)+0x90))
	case v >= -2048 && v <= 2047 && !(v >= -16 && v <= 47):
		e.buf = append(e.buf, int2Base+byte((v+0x800)>>8), byte(v))
	case v >= -262144 && v <= 262143 && !(v >= -2048 && v <= 2047):
		e.buf = append(e.buf, int3Base+byte((v+0x40000)>>16), byte(v>>8), byte(v))
	default:
		e.buf = append(e.buf, tagInt, byte(v>>24), byte(v>>16), byte(v>>8), byte(v))
	}
}

func (e *Encoder) writeLong(v int64) {
	switch {
	case v >= -8 && v <= 15:
		e.buf = append(e.buf, byte(v+0xe0))
	case v >= -2048 && v <= 2047 && !(v >= -8 && v <= 15):
		e.buf = append(e.buf, long2Base+byte((v+0x800)>>8), byte(v))
	case v >= -262144 && v <= 262143 && !(v >= -2048 && v <= 2047):
		e.buf = append(e.buf, long3Base+byte((v+0x40000)>>16), byte(v>>8), byte(v))
	case v >= math.MinInt32 && v <= math.MaxInt32:
		e.buf = append(e.buf, tagLongInt, byte(v>>24), byte(v>>16), byte(v>>8), byte(v))
	default:
		e.buf = append(e.buf, tagLong,
			byte(v>>56), byte(v>>48), byte(v>>40), byte(v>>32),
			byte(v>>24), byte(v>>16), byte(v>>8), byte(v))
	}
}

func (e *Encoder) writeDouble(v float64) error {
	if math.IsNaN(v) || math.IsInf(v, 0) {
		return ErrUnsupportedValue
	}
	switch {
	case v == 0:
		e.buf = append(e.buf, 0x5b)
	case v == 1:
		e.buf = append(e.buf, 0x5c)
	case v >= -128 && v <= 127 && v == float64(int8(v)):
		e.buf = append(e.buf, tagDoubleByte, byte(int8(v)))
	case v >= -32768 && v <= 32767 && v == float64(int16(v)):
		s := int16(v)
		e.buf = append(e.buf, tagDoubleShort, byte(s>>8), byte(s))
	case v == float64(math.Float32frombits(math.Float32bits(float32(v)))):
		f := math.Float32bits(float32(v))
		e.buf = append(e.buf, tagDoubleFloat, byte(f>>24), byte(f>>16), byte(f>>8), byte(f))
	default:
		b := math.Float64bits(v)
		e.buf = append(e.buf, tagDouble,
			byte(b>>56), byte(b>>48), byte(b>>40), byte(b>>32),
			byte(b>>24), byte(b>>16), byte(b>>8), byte(b))
	}
	return nil
}

const (
	compactStrMax  = 31
	shortStrMax    = 1023
	chunkStringMax = chunkMax - 1 // max runes per string chunk
	compactBinMax  = 15
	shortBinMax    = 1023
	chunkBinMax    = chunkMax - 1 // max bytes per binary chunk
)

// writeString emits a UTF-8 string using compact, short or chunked (R/S)
// encodings. Chunk lengths count runes per the Hessian grammar.
func (e *Encoder) writeString(s string) {
	runes := []rune(s)
	n := len(runes)
	if n == 0 {
		e.buf = append(e.buf, 0x00)
		return
	}
	if n <= compactStrMax {
		e.buf = append(e.buf, byte(n))
		e.buf = append(e.buf, s...)
		return
	}
	if n <= shortStrMax {
		e.buf = append(e.buf, strShortBase+byte(n>>8), byte(n))
		e.buf = append(e.buf, s...)
		return
	}

	off := 0
	remaining := n
	for remaining > chunkStringMax {
		// Advance by runes, so the u16 header counts characters.
		end := off + chunkStringMax
		e.buf = append(e.buf, tagStringChunk,
			byte(chunkStringMax>>8), byte(chunkStringMax&0xff))
		e.buf = append(e.buf, string(runes[off:end])...)
		off = end
		remaining -= chunkStringMax
	}
	e.buf = append(e.buf, tagStringFinal, byte(remaining>>8), byte(remaining))
	e.buf = append(e.buf, string(runes[off:])...)
}

// writeBinary emits []byte using compact, short or chunked (A/B) encodings.
func (e *Encoder) writeBinary(data []byte) {
	n := len(data)
	if n == 0 {
		e.buf = append(e.buf, binCompactBase)
		return
	}
	if n <= compactBinMax {
		e.buf = append(e.buf, binCompactBase+byte(n))
		e.buf = append(e.buf, data...)
		return
	}
	if n <= shortBinMax {
		e.buf = append(e.buf, binShortBase+byte(n>>8), byte(n))
		e.buf = append(e.buf, data...)
		return
	}

	off := 0
	for n-off > chunkBinMax {
		e.buf = append(e.buf, tagBinaryChunk,
			byte(chunkBinMax>>8), byte(chunkBinMax&0xff))
		e.buf = append(e.buf, data[off:off+chunkBinMax]...)
		off += chunkBinMax
	}
	rem := n - off
	e.buf = append(e.buf, tagBinaryFinal, byte(rem>>8), byte(rem))
	e.buf = append(e.buf, data[off:]...)
}

func (e *Encoder) writeDate(t time.Time) {
	ms := t.UnixMilli()
	if ms%60000 == 0 {
		mins := ms / 60000
		if mins >= math.MinInt32 && mins <= math.MaxInt32 {
			e.buf = append(e.buf, tagDateMinutes,
				byte(mins>>24), byte(mins>>16), byte(mins>>8), byte(mins))
			return
		}
	}
	e.buf = append(e.buf, tagDateMillis,
		byte(ms>>56), byte(ms>>48), byte(ms>>40), byte(ms>>32),
		byte(ms>>24), byte(ms>>16), byte(ms>>8), byte(ms))
}
