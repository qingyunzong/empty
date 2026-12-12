package rdb

import (
	"fmt"
	"strconv"
)

// EventKind identifies one item in the RDB stream. Key/value events are the
// only events that carry snapshot objects; the other kinds expose the stream
// metadata that is useful to importers.
type EventKind uint8

const (
	EventHeader EventKind = iota
	EventAux
	EventSelectDB
	EventResizeDB
	EventKeyValue
	EventFunction
	EventEnd
)

func (k EventKind) String() string {
	switch k {
	case EventHeader:
		return "header"
	case EventAux:
		return "aux"
	case EventSelectDB:
		return "selectdb"
	case EventResizeDB:
		return "resizedb"
	case EventKeyValue:
		return "keyvalue"
	case EventFunction:
		return "function"
	case EventEnd:
		return "end"
	default:
		return "event(" + strconv.Itoa(int(k)) + ")"
	}
}

// ValueType is the RDB object type byte. The numeric values match the
// RDB_TYPE_* constants used by Redis.
type ValueType uint8

// RDBType is an alias for ValueType.
type RDBType = ValueType

const (
	TypeString           ValueType = 0
	TypeList             ValueType = 1
	TypeSet              ValueType = 2
	TypeZSet             ValueType = 3
	TypeHash             ValueType = 4
	TypeZSet2            ValueType = 5
	TypeModule           ValueType = 6
	TypeModule2          ValueType = 7
	TypeHashZipmap       ValueType = 9
	TypeListZiplist      ValueType = 10
	TypeSetIntset        ValueType = 11
	TypeZSetZiplist      ValueType = 12
	TypeHashZiplist      ValueType = 13
	TypeListQuicklist    ValueType = 14
	TypeStreamListpacks  ValueType = 15
	TypeHashListpack     ValueType = 16
	TypeZSetListpack     ValueType = 17
	TypeListQuicklist2   ValueType = 18
	TypeStreamListpacks2 ValueType = 19
	TypeSetListpack      ValueType = 20
	TypeStreamListpacks3 ValueType = 21
	TypeHashMetadata22   ValueType = 22
	TypeHashListpackEx23 ValueType = 23
	TypeHashMetadata     ValueType = 24
	TypeHashListpackEx   ValueType = 25
)

func (t ValueType) String() string {
	switch t {
	case TypeString:
		return "string"
	case TypeList:
		return "list"
	case TypeSet:
		return "set"
	case TypeZSet, TypeZSet2:
		return "zset"
	case TypeHash:
		return "hash"
	case TypeModule, TypeModule2:
		return "module"
	case TypeHashZipmap:
		return "hash-zipmap"
	case TypeListZiplist:
		return "list-ziplist"
	case TypeSetIntset:
		return "set-intset"
	case TypeZSetZiplist:
		return "zset-ziplist"
	case TypeHashZiplist:
		return "hash-ziplist"
	case TypeListQuicklist:
		return "list-quicklist"
	case TypeStreamListpacks, TypeStreamListpacks2, TypeStreamListpacks3:
		return "stream"
	case TypeHashListpack:
		return "hash-listpack"
	case TypeZSetListpack:
		return "zset-listpack"
	case TypeListQuicklist2:
		return "list-quicklist2"
	case TypeSetListpack:
		return "set-listpack"
	case TypeHashMetadata22, TypeHashMetadata:
		return "hash-metadata"
	case TypeHashListpackEx23, TypeHashListpackEx:
		return "hash-listpack-ex"
	default:
		return fmt.Sprintf("type(%d)", uint8(t))
	}
}

// FieldValue is one hash field/value pair.
type FieldValue struct {
	Field []byte
	Value []byte
}

// ZMember is one sorted-set member and its score.
type ZMember struct {
	Member []byte
	Score  float64
}

// StreamEntry is a stream entry ID and the opaque listpack payload that
// follows it in an RDB stream object.
type StreamEntry struct {
	ID       []byte
	Listpack []byte
}

// Entry is one Redis key/value object.
//
// String values use Value. Lists and sets use Values. Hashes use Hash, and
// sorted sets use ZSet. Streams use Stream. The byte slices are owned by the
// returned Entry and remain valid until the caller discards the Entry.
type Entry struct {
	DB     uint64
	Key    []byte
	Type   ValueType
	Value  []byte
	Values [][]byte
	Hash   []FieldValue
	ZSet   []ZMember
	Stream []StreamEntry

	// Integer is true when Redis stored the string using one of its compact
	// integer encodings. Value still contains the canonical decimal form.
	Integer  bool
	IntValue int64

	// ExpireAtMs is the absolute Unix time in milliseconds, or -1 when the
	// entry has no expiry.
	ExpireAtMs    int64
	HasExpiration bool

	// Idle and Freq are populated when the RDB contains the corresponding
	// LRU/LFU metadata before the value.
	Idle    uint64
	HasIdle bool
	Freq    uint8
	HasFreq bool
}

// Event is one item in the RDB stream. For EventKeyValue, the embedded Entry
// contains the object.
type Event struct {
	Kind    EventKind
	Offset  int64
	Version int

	AuxKey   []byte
	AuxValue []byte
	DBSize   uint64
	Expires  uint64
	Function []byte
	Entry
}
