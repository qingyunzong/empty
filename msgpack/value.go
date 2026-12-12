package msgpack

import (
	"math"
	"time"
)

// Kind 标识一个 MessagePack 值的类型族。
type Kind uint8

const (
	KindNil Kind = iota
	KindBool
	KindInt   // int64，统一承载正负整数
	KindUint  // uint64，承载超出 int64 范围的无符号整数
	KindFloat // float64
	KindString
	KindBinary
	KindArray
	KindMap
	KindExt       // 自定义扩展
	KindTimestamp // ext type -1 的语义化表示
)

// MapEntry 是有序 map 中的一个键值对，保留线路上的顺序。
type MapEntry struct {
	Key   Value
	Value Value
}

// Ext 表示一个 MessagePack 扩展值：类型号加不透明 payload（已拷贝）。
type Ext struct {
	Type int8
	Data []byte
}

// Value 是 MessagePack 值的通用表示。字符串、二进制与扩展 payload 均持有独立拷贝，
// 解码器复用内部读取缓冲不会影响已经产出的 Value。
type Value struct {
	Kind      Kind
	Bool      bool
	Int       int64
	Uint      uint64
	Float     float64
	Str       string
	Bin       []byte
	Array     []Value
	Map       []MapEntry
	Ext       Ext
	Timestamp time.Time
}

// 以下构造器均返回各自 Kind 的零值，便于调用方组装数据。

func NilValue() Value            { return Value{Kind: KindNil} }
func BoolValue(b bool) Value     { return Value{Kind: KindBool, Bool: b} }
func IntValue(i int64) Value     { return Value{Kind: KindInt, Int: i} }
func UintValue(u uint64) Value   { return Value{Kind: KindUint, Uint: u} }
func FloatValue(f float64) Value { return Value{Kind: KindFloat, Float: f} }
func StringValue(s string) Value { return Value{Kind: KindString, Str: s} }
func BinaryValue(b []byte) Value { v := Value{Kind: KindBinary}; v.Bin = append(v.Bin, b...); return v }
func ArrayValue(items ...Value) Value {
	return Value{Kind: KindArray, Array: append([]Value(nil), items...)}
}
func MapValue(entries ...MapEntry) Value {
	return Value{Kind: KindMap, Map: append([]MapEntry(nil), entries...)}
}

// KV 构造一个有序 map 条目。
func KV(key, val Value) MapEntry { return MapEntry{Key: key, Value: val} }

// ExtValue 构造扩展值，payload 会被拷贝。
func ExtValue(typ int8, data []byte) Value {
	v := Value{Kind: KindExt}
	v.Ext.Type = typ
	v.Ext.Data = append([]byte(nil), data...)
	return v
}

// TimestampValue 构造一个时间戳值（线路上编码为 ext type -1）。
func TimestampValue(t time.Time) Value {
	return Value{Kind: KindTimestamp, Timestamp: t.UTC()}
}

// Equal 做结构性深比较。时间戳按时刻比较，与表示位置无关。
func (v Value) Equal(o Value) bool {
	if v.Kind != o.Kind {
		return false
	}
	switch v.Kind {
	case KindNil:
		return true
	case KindBool:
		return v.Bool == o.Bool
	case KindInt:
		return v.Int == o.Int
	case KindUint:
		return v.Uint == o.Uint
	case KindFloat:
		// NaN != NaN，按 IEEE-754 语义把两个 NaN 视为相等。
		return v.Float == o.Float || (math.IsNaN(v.Float) && math.IsNaN(o.Float))
	case KindString:
		return v.Str == o.Str
	case KindBinary:
		return string(v.Bin) == string(o.Bin)
	case KindArray:
		if len(v.Array) != len(o.Array) {
			return false
		}
		for i := range v.Array {
			if !v.Array[i].Equal(o.Array[i]) {
				return false
			}
		}
		return true
	case KindMap:
		if len(v.Map) != len(o.Map) {
			return false
		}
		for i := range v.Map {
			if !v.Map[i].Key.Equal(o.Map[i].Key) || !v.Map[i].Value.Equal(o.Map[i].Value) {
				return false
			}
		}
		return true
	case KindExt:
		return v.Ext.Type == o.Ext.Type && string(v.Ext.Data) == string(o.Ext.Data)
	case KindTimestamp:
		return v.Timestamp.Equal(o.Timestamp)
	default:
		return false
	}
}
