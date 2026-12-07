package wtinylfu

import (
	"math"
	"reflect"
	"unsafe"
)

const (
	fnvOffset64 = 14695981039346656037
	fnvPrime64  = 1099511628211
	hashSeed    = 0x243f6a8885a308d3
)

// splitmix64 is a deterministic 64-bit mixing function used to derive
// well-distributed hashes and independent per-row sketch indexes.
func splitmix64(x uint64) uint64 {
	x += 0x9e3779b97f4a7c15
	x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9
	x = (x ^ (x >> 27)) * 0x94d049bb133111eb
	return x ^ (x >> 31)
}

func fnvBytes(seed uint64, b []byte) uint64 {
	h := fnvOffset64 ^ seed
	for _, c := range b {
		h ^= uint64(c)
		h *= fnvPrime64
	}
	return splitmix64(h)
}

func hashString(s string) uint64 {
	if len(s) == 0 {
		return splitmix64(fnvOffset64 ^ hashSeed)
	}
	b := unsafe.Slice(unsafe.StringData(s), len(s))
	return fnvBytes(hashSeed, b)
}

func hashUint(x uint64) uint64 {
	return splitmix64(x ^ hashSeed)
}

// StringHasher returns a hasher for string-like key types.
func StringHasher[K ~string]() func(K) uint64 {
	return func(k K) uint64 { return hashString(string(k)) }
}

// Integer is the constraint covering all built-in integer kinds.
type Integer interface {
	~int | ~int8 | ~int16 | ~int32 | ~int64 |
		~uint | ~uint8 | ~uint16 | ~uint32 | ~uint64 | ~uintptr
}

// IntegerHasher returns a hasher for integer-like key types.
func IntegerHasher[K Integer]() func(K) uint64 {
	return func(k K) uint64 { return hashUint(uint64(k)) }
}

// ComparableHasher returns a generic hasher for any comparable key type.
// Common built-in kinds are hashed on a fast path; all other kinds use a
// reflection-based walk that remains allocation-light and deterministic.
func ComparableHasher[K comparable]() func(K) uint64 {
	return func(k K) uint64 {
		switch x := any(k).(type) {
		case string:
			return hashString(x)
		case bool:
			if x {
				return hashUint(1)
			}
			return hashUint(0)
		case int:
			return hashUint(uint64(x))
		case int8:
			return hashUint(uint64(x))
		case int16:
			return hashUint(uint64(x))
		case int32:
			return hashUint(uint64(x))
		case int64:
			return hashUint(uint64(x))
		case uint:
			return hashUint(uint64(x))
		case uint8:
			return hashUint(uint64(x))
		case uint16:
			return hashUint(uint64(x))
		case uint32:
			return hashUint(uint64(x))
		case uint64:
			return hashUint(x)
		case uintptr:
			return hashUint(uint64(x))
		case float32:
			return hashUint(uint64(math.Float32bits(x)))
		case float64:
			return hashUint(math.Float64bits(x))
		default:
			return reflectHash(reflect.ValueOf(k))
		}
	}
}

type hashState struct {
	h uint64
}

func (s *hashState) writeByte(b byte) {
	s.h ^= uint64(b)
	s.h *= fnvPrime64
}

func (s *hashState) writeUint64(x uint64) {
	for i := 0; i < 8; i++ {
		s.writeByte(byte(x))
		x >>= 8
	}
}

func (s *hashState) writeString(str string) {
	s.writeUint64(uint64(len(str)))
	for i := 0; i < len(str); i++ {
		s.writeByte(str[i])
	}
}

// reflectHash hashes arbitrary comparable values by walking their structure.
// Kind tags disambiguate shapes; map entries are combined commutatively so
// randomized Go map iteration does not affect the result.
func reflectHash(v reflect.Value) uint64 {
	st := &hashState{h: fnvOffset64 ^ hashSeed}
	st.hashValue(v)
	return splitmix64(st.h)
}
func (s *hashState) hashValue(v reflect.Value) {
	s.writeByte(byte(v.Kind()))
	switch v.Kind() {
	case reflect.Bool:
		if v.Bool() {
			s.writeByte(1)
		} else {
			s.writeByte(0)
		}
	case reflect.Int, reflect.Int8, reflect.Int16, reflect.Int32, reflect.Int64:
		s.writeUint64(uint64(v.Int()))
	case reflect.Uint, reflect.Uint8, reflect.Uint16, reflect.Uint32, reflect.Uint64, reflect.Uintptr:
		s.writeUint64(v.Uint())
	case reflect.Float32:
		s.writeUint64(uint64(math.Float32bits(float32(v.Float()))))
	case reflect.Float64:
		s.writeUint64(math.Float64bits(v.Float()))
	case reflect.Complex64:
		c := v.Complex()
		s.writeUint64(uint64(math.Float32bits(float32(real(c)))))
		s.writeUint64(uint64(math.Float32bits(float32(imag(c)))))
	case reflect.Complex128:
		c := v.Complex()
		s.writeUint64(math.Float64bits(real(c)))
		s.writeUint64(math.Float64bits(imag(c)))
	case reflect.String:
		s.writeString(v.String())
	case reflect.Array:
		for i := 0; i < v.Len(); i++ {
			s.hashValue(v.Index(i))
		}
	case reflect.Struct:
		for i := 0; i < v.NumField(); i++ {
			s.hashValue(v.Field(i))
		}
	case reflect.Ptr, reflect.Chan, reflect.UnsafePointer:
		s.writeUint64(uint64(v.Pointer()))
	case reflect.Interface:
		if v.IsNil() {
			s.writeByte(0)
			return
		}
		s.writeString(v.Elem().Type().String())
		s.hashValue(v.Elem())
	case reflect.Map:
		var acc uint64
		iter := v.MapRange()
		for iter.Next() {
			entry := &hashState{h: fnvOffset64}
			entry.hashValue(iter.Key())
			entry.hashValue(iter.Value())
			acc ^= splitmix64(entry.h)
		}
		s.writeUint64(acc)
	}
}
