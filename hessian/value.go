package hessian

import "time"

// ValueKind enumerates the Hessian-level type of a decoded Value.
type ValueKind uint8

const (
	KindNull ValueKind = iota
	KindBool
	KindInt
	KindLong
	KindDouble
	KindString
	KindBinary
	KindDate
	KindList
	KindMap
	KindObject
	// Typed homogeneous scalar lists keep elements in pointer-free backing
	// arrays, so dense numeric decoding incurs no GC write barriers.
	KindIntList
	KindLongList
	KindDoubleList
	KindBoolList
	KindStringList
)

// Value is a compact, mostly pointer-free representation of a Hessian value
// used by the allocation-sensitive DecodeValues fast path. Scalars are stored
// inline so decoding large numeric/string lists does not box every leaf into
// an interface; composites reference a stable valueID header that survives
// slice growth and preserves reference identity, including cyclic graphs.
type Value struct {
	kind ValueKind
	b    bool
	i    int64
	f    float64
	// ptr holds the single pointer-bearing payload (string, binary,
	// *Object or *valueID). Keeping one pointer slot leaves the scalar
	// fields inline for dense numeric lists.
	ptr any
}

type mapValue struct {
	keys   []Value
	values []Value
}

// valueID is the stable identity of a reference-tracked container. The slice
// behind a variable-length list may be reallocated while filling, but the
// header pointer never changes, so references stay valid.
type valueID struct {
	list []Value
	mp   *mapValue
}

// Kind returns the Hessian type tag.
func (v Value) Kind() ValueKind { return v.kind }

// Bool returns the boolean value.
func (v Value) Bool() bool { return v.b }

// Int returns the signed integer for both int and long kinds.
func (v Value) Int() int64 { return v.i }

// Double returns the floating point value.
func (v Value) Double() float64 { return v.f }

// Str returns the string value.
func (v Value) Str() string {
	if s, ok := v.ptr.(string); ok {
		return s
	}
	return ""
}

// Binary returns the binary payload.
func (v Value) Binary() []byte {
	if b, ok := v.ptr.([]byte); ok {
		return b
	}
	return nil
}

// Time returns the date value.
func (v Value) Time() time.Time { return time.UnixMilli(v.i).UTC() }

// List returns child values for a Hessian list.
// List returns child values for a Hessian list.
func (v Value) List() []Value {
	if h := v.header(); h != nil {
		return h.list
	}
	return nil
}

// ListLen returns the number of list elements.
func (v Value) ListLen() int {
	if h := v.header(); h != nil {
		return len(h.list)
	}
	return 0
}

// ListAt returns the i-th list element.
func (v Value) ListAt(i int) Value {
	return v.header().list[i]
}

// Map returns parallel key/value slices for a Hessian map.
func (v Value) Map() (keys, values []Value) {
	if h := v.header(); h != nil && h.mp != nil {
		return h.mp.keys, h.mp.values
	}
	return nil, nil
}

// Object returns the generic object for a class instance.
func (v Value) Object() *Object {
	if o, ok := v.ptr.(*Object); ok {
		return o
	}
	return nil
}

func (v Value) header() *valueID {
	if h, ok := v.ptr.(*valueID); ok {
		return h
	}
	return nil
}

// Interface converts the compact representation into the generic any-based
// form returned by Decode. The conversion preserves shared reference identity
// and terminates on cyclic graphs.
func (v Value) Interface() any {
	c := &valueConverter{seen: make(map[*valueID]any)}
	return c.convert(v)
}

type valueConverter struct {
	seen map[*valueID]any
}

func (c *valueConverter) convert(v Value) any {
	switch v.kind {
	case KindNull:
		return nil
	case KindBool:
		return v.b
	case KindInt:
		return int32(v.i)
	case KindLong:
		return v.i
	case KindDouble:
		return v.f
	case KindString:
		return v.Str()
	case KindBinary:
		return v.Binary()
	case KindDate:
		return v.Time()
	case KindObject:
		return v.Object()
	case KindIntList:
		src := v.IntList()
		out := make([]any, len(src))
		for i, x := range src {
			out[i] = x
		}
		return out
	case KindLongList:
		src := v.LongList()
		out := make([]any, len(src))
		for i, x := range src {
			out[i] = x
		}
		return out
	case KindDoubleList:
		src := v.DoubleList()
		out := make([]any, len(src))
		for i, x := range src {
			out[i] = x
		}
		return out
	case KindBoolList:
		src := v.BoolList()
		out := make([]any, len(src))
		for i, x := range src {
			out[i] = x
		}
		return out
	case KindStringList:
		src := v.StringList()
		out := make([]any, len(src))
		for i, x := range src {
			out[i] = x
		}
		return out
	case KindList:
		h := v.header()
		if cached, ok := c.seen[h]; ok {
			return cached
		}
		out := make([]any, len(h.list))
		c.seen[h] = out
		for i, child := range h.list {
			out[i] = c.convert(child)
		}
		return out
	case KindMap:
		h := v.header()
		if cached, ok := c.seen[h]; ok {
			return cached
		}
		out := make(map[any]any, len(h.mp.keys))
		c.seen[h] = out
		for i, k := range h.mp.keys {
			out[c.convert(k)] = c.convert(h.mp.values[i])
		}
		return out
	default:
		return nil
	}
}

// IntList returns the backing int32 slice for KindIntList.
func (v Value) IntList() []int32 {
	if x, ok := v.ptr.([]int32); ok {
		return x
	}
	return nil
}

// LongList returns the backing int64 slice for KindLongList.
func (v Value) LongList() []int64 {
	if x, ok := v.ptr.([]int64); ok {
		return x
	}
	return nil
}

// DoubleList returns the backing float64 slice for KindDoubleList.
func (v Value) DoubleList() []float64 {
	if x, ok := v.ptr.([]float64); ok {
		return x
	}
	return nil
}

// BoolList returns the backing bool slice for KindBoolList.
func (v Value) BoolList() []bool {
	if x, ok := v.ptr.([]bool); ok {
		return x
	}
	return nil
}

// StringList returns the backing string slice for KindStringList.
func (v Value) StringList() []string {
	if x, ok := v.ptr.([]string); ok {
		return x
	}
	return nil
}
