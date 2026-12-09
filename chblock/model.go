package chblock

// ValueKind describes the decoded Go representation carried by a Value.
type ValueKind uint8

const (
	ValueNull ValueKind = iota
	ValueUInt
	ValueInt
	ValueFloat
	ValueText
	ValueBytes
	ValueArray
	ValueTuple
	ValueMap
)

// MapEntry is one key/value pair in a decoded Map.
type MapEntry struct {
	Key   Value
	Value Value
}

// Value is a lazily typed decoded column value. Numeric widths wider than 64 bits
// and FixedString values retain their exact little-endian/raw bytes in Raw.
type Value struct {
	Kind  ValueKind
	Null  bool
	U     uint64
	I     int64
	F     float64
	Text  string
	Raw   []byte
	Array []Value
	Tuple []Value
	Map   []MapEntry
}

// Column is one decoded column. Values is the row-oriented logical view used by
// both encoders and callers. Structural fields preserve validated Native
// columnar details when available.
type Column struct {
	Name     string
	Type     string
	TypeInfo *TypeInfo
	Rows     uint64
	Values   []Value

	// Native Array/Map cumulative offsets.
	Offsets []uint64

	// Native Nullable null mask, one byte per row.
	NullMask []byte

	// Native LowCardinality state.
	Dictionary []Value
	Indexes    []uint64
	IndexWidth int
	Flags      uint64

	// Child columns for Array, Nullable, Tuple and Map. For Array/Nullable the
	// first child is the dense payload; Tuple has one child per component; Map
	// has key and value children.
	Children []*Column
}

// Block is a validated and decoded column block.
type Block struct {
	Format  Format
	Info    BlockInfo
	Rows    uint64
	Columns []Column

	// BytesRead is the number of protocol bytes consumed from the source.
	BytesRead int64
}

// BlockInfo is the optional Native TCP prefix.
type BlockInfo struct {
	Present           bool
	Overflows         bool
	Bucket            int32
	OutOfOrderBuckets []int32
	UnknownFields     []InfoField
}

// InfoField records a parsed BlockInfo field ID.
type InfoField struct {
	ID    uint64
	Value []byte
}

// ColumnSpec describes a RowBinary schema without wire names/types header.
type ColumnSpec struct {
	Name string
	Type string
}

// Report is the validation summary returned by Validate helpers.
type Report struct {
	Format    Format
	Rows      uint64
	Columns   int
	BytesRead int64
	Checks    []string
}

// Report builds a compact validation report from a decoded block.
func (b *Block) Report() *Report {
	if b == nil {
		return &Report{}
	}
	r := &Report{
		Format:    b.Format,
		Rows:      b.Rows,
		Columns:   len(b.Columns),
		BytesRead: b.BytesRead,
		Checks:    make([]string, 0, len(b.Columns)+4),
	}
	r.Checks = append(r.Checks, "varuint", "memory_budget", "declared_limits")
	for _, col := range b.Columns {
		switch {
		case col.TypeInfo != nil && col.TypeInfo.Kind == KindLowCardinality:
			r.Checks = append(r.Checks, "low_cardinality_width:"+col.Name)
		case hasArray(col.TypeInfo):
			r.Checks = append(r.Checks, "array_offsets:"+col.Name)
		case col.TypeInfo != nil && col.TypeInfo.Kind == KindNullable:
			r.Checks = append(r.Checks, "nullable_mask:"+col.Name)
		}
	}
	return r
}

func hasArray(t *TypeInfo) bool {
	if t == nil {
		return false
	}
	if t.Kind == KindArray || t.Kind == KindMap {
		return true
	}
	for _, arg := range t.Args {
		if hasArray(arg) {
			return true
		}
	}
	return false
}
