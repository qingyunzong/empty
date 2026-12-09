package chblock

import (
	"errors"
	"io"
	"math"
	"unsafe"
)

// DecodeRowBinary decodes row-oriented RowBinary using the supplied schema.
// RowBinary has no row count in the wire header; decoding stops at EOF and
// enforces Config.MaxRows while growing each column through budgeted slices.
func DecodeRowBinary(r io.Reader, schema []ColumnSpec, opts ...Option) (*Block, error) {
	cfg, err := resolveConfig(opts)
	if err != nil {
		return nil, err
	}
	d, err := newDecoder(r, cfg, FormatRowBinary)
	if err != nil {
		return nil, err
	}
	return d.decodeRowBinary(schema, FormatRowBinary)
}

// DecodeRowBinaryWithNamesAndTypes reads the VarUInt column count and
// name/type header, then decodes row-oriented values until EOF.
func DecodeRowBinaryWithNamesAndTypes(r io.Reader, opts ...Option) (*Block, error) {
	cfg, err := resolveConfig(opts)
	if err != nil {
		return nil, err
	}
	d, err := newDecoder(r, cfg, FormatRowBinaryWithNamesAndTypes)
	if err != nil {
		return nil, err
	}
	columnCount, err := d.varUInt("names/types column count")
	if err != nil {
		return nil, err
	}
	if columnCount > d.cfg.MaxColumns {
		return nil, d.fail(CodeTooManyColumns, ErrTooManyColumns, "names/types header", "column count %d exceeds MaxColumns %d", columnCount, d.cfg.MaxColumns)
	}
	count, err := intFromCount(columnCount)
	if err != nil {
		return nil, d.fail(CodeBudget, err, "names/types header", "column count does not fit Go int")
	}
	schema := make([]ColumnSpec, count)
	for i := range schema {
		name, err := d.boundedString(int64(d.cfg.MaxNameLength), "column name")
		if err != nil {
			return nil, err
		}
		typeText, err := d.boundedString(int64(d.cfg.MaxTypeLength), "column type")
		if err != nil {
			return nil, err
		}
		schema[i] = ColumnSpec{Name: name, Type: typeText}
	}
	return d.decodeRowBinary(schema, FormatRowBinaryWithNamesAndTypes)
}

// DecodeRowBinaryWithConfig uses an explicit normalized configuration.
func DecodeRowBinaryWithConfig(r io.Reader, schema []ColumnSpec, cfg Config) (*Block, error) {
	cfg, err := cfg.Normalize()
	if err != nil {
		return nil, err
	}
	d, err := newDecoder(r, cfg, FormatRowBinary)
	if err != nil {
		return nil, err
	}
	return d.decodeRowBinary(schema, FormatRowBinary)
}

func (d *decoder) decodeRowBinary(schema []ColumnSpec, format Format) (*Block, error) {
	typeInfos := make([]*TypeInfo, len(schema))
	columns := make([]Column, len(schema))
	for i, spec := range schema {
		ti, err := parseType(spec.Type)
		if err != nil {
			return nil, annotateColumn(err, spec.Name, string(format))
		}
		typeInfos[i] = ti
		columns[i] = Column{Name: spec.Name, Type: spec.Type, TypeInfo: ti}
	}
	block := &Block{Format: format, Columns: columns}

	var rows uint64
	for {
		if rows >= d.cfg.MaxRows {
			return nil, d.fail(CodeTooManyRows, ErrTooManyRows, "RowBinary", "row count reached MaxRows %d", d.cfg.MaxRows)
		}
		if _, err := d.q.PeekByte(); err != nil {
			if errors.Is(err, io.EOF) {
				break
			}
			return nil, d.fail(CodeReader, err, "RowBinary", "peeking next row: %v", err)
		}
		for i, ti := range typeInfos {
			value, err := d.decodeRowValue(ti, 0)
			if err != nil {
				return nil, annotateColumn(err, schema[i].Name, string(format))
			}
			if err := appendColumnValue(&block.Columns[i], value, d.bud); err != nil {
				return nil, d.fail(CodeBudget, err, "RowBinary values", "column %s exceeds memory budget", schema[i].Name)
			}
		}
		rows++
	}
	block.Rows = rows
	block.BytesRead = d.q.offset
	return block, nil
}

func appendColumnValue(col *Column, value Value, bud *budget) error {
	n := len(col.Values)
	if n < cap(col.Values) {
		col.Values = append(col.Values, value)
		return nil
	}
	newCapacity := 1
	if n > 0 {
		if n < 1024 {
			newCapacity = 2 * n
		} else {
			newCapacity = n + n/4
		}
	}
	oldCapacity := cap(col.Values)
	if oldCapacity > 0 {
		oldBytes, err := countByteSize[Value](uint64(oldCapacity))
		if err != nil {
			return err
		}
		bud.release(oldBytes)
	}
	if err := chargeCount[Value](bud, uint64(newCapacity)); err != nil {
		return err
	}
	next := make([]Value, newCapacity)
	copy(next, col.Values)
	col.Values = append(next[:n], value)
	return nil
}

func countByteSize[T any](count uint64) (int64, error) {
	size := uint64(unsafe.Sizeof(*new(T)))
	if count > uint64(math.MaxInt64)/size {
		return 0, ErrBudgetExceeded
	}
	return int64(count * size), nil
}

func (d *decoder) decodeRowValue(t *TypeInfo, depth int) (Value, error) {
	if t == nil {
		return Value{}, d.fail(CodeInvalidType, ErrInvalidType, "RowBinary type", "nil type")
	}
	if depth > d.cfg.MaxNestingDepth {
		return Value{}, d.fail(CodeNestingTooDeep, ErrNestingTooDeep, "RowBinary", "nesting depth exceeds %d", d.cfg.MaxNestingDepth)
	}
	switch t.Kind {
	case KindNothing:
		return Value{Kind: ValueNull, Null: true}, nil

	case KindNullable:
		flag, err := d.boolByte("Nullable null flag")
		if err != nil {
			return Value{}, err
		}
		if flag {
			return Value{Kind: ValueNull, Null: true}, nil
		}
		if len(t.Args) != 1 {
			return Value{}, d.fail(CodeInvalidType, ErrInvalidType, "Nullable", "Nullable requires one argument")
		}
		return d.decodeRowValue(t.Args[0], depth+1)

	case KindLowCardinality:
		if len(t.Args) != 1 {
			return Value{}, d.fail(CodeInvalidType, ErrInvalidType, "LowCardinality", "LowCardinality requires one argument")
		}
		// RowBinary makes LowCardinality transparent.
		return d.decodeRowValue(t.Args[0], depth+1)

	case KindString:
		text, err := d.boundedString(d.cfg.MaxStringBytes, "RowBinary String")
		if err != nil {
			return Value{}, err
		}
		return Value{Kind: ValueText, Text: text}, nil

	case KindFixedString:
		width := t.Fixed
		if width <= 0 {
			width = 16
		}
		raw, err := d.readBytes(uint64(width), "RowBinary FixedString")
		if err != nil {
			return Value{}, err
		}
		return Value{Kind: ValueBytes, Raw: raw}, nil

	case KindUInt8, KindUInt16, KindUInt32, KindUInt64, KindBool,
		KindInt8, KindInt16, KindInt32, KindInt64, KindFloat32, KindFloat64:
		width := fixedWidth(t.Kind)
		bits, err := d.fixedUint(width, t.Name)
		if err != nil {
			return Value{}, err
		}
		return numericValue(t.Kind, bits), nil

	case KindUInt128, KindUInt256, KindInt128, KindInt256:
		width := fixedWidth(t.Kind)
		raw, err := d.readBytes(uint64(width), t.Name)
		if err != nil {
			return Value{}, err
		}
		return Value{Kind: ValueBytes, Raw: raw}, nil

	case KindArray:
		if len(t.Args) != 1 {
			return Value{}, d.fail(CodeInvalidType, ErrInvalidType, "Array", "Array requires one argument")
		}
		count, err := d.varUInt("RowBinary Array element count")
		if err != nil {
			return Value{}, err
		}
		if count > d.cfg.MaxArrayElements {
			return Value{}, d.fail(CodeArrayCount, ErrArrayCount, "Array", "declared element count %d exceeds MaxArrayElements %d; allocation refused", count, d.cfg.MaxArrayElements)
		}
		if err := chargeCount[Value](d.bud, count); err != nil {
			return Value{}, d.fail(CodeBudget, err, "Array", "element slice exceeds budget")
		}
		elements, err := makeValueSlice(count)
		if err != nil {
			return Value{}, d.fail(CodeBudget, err, "Array", "%v", err)
		}
		for i := range elements {
			elements[i], err = d.decodeRowValue(t.Args[0], depth+1)
			if err != nil {
				return Value{}, err
			}
		}
		return Value{Kind: ValueArray, Array: elements}, nil

	case KindTuple:
		if len(t.Args) == 0 {
			return Value{}, d.fail(CodeInvalidType, ErrInvalidType, "Tuple", "Tuple requires arguments")
		}
		if err := chargeCount[Value](d.bud, uint64(len(t.Args))); err != nil {
			return Value{}, d.fail(CodeBudget, err, "Tuple", "tuple slice exceeds budget")
		}
		values, err := makeValueSlice(uint64(len(t.Args)))
		if err != nil {
			return Value{}, d.fail(CodeBudget, err, "Tuple", "%v", err)
		}
		for i, arg := range t.Args {
			values[i], err = d.decodeRowValue(arg, depth+1)
			if err != nil {
				return Value{}, err
			}
		}
		return Value{Kind: ValueTuple, Tuple: values}, nil

	case KindMap:
		if len(t.Args) != 2 {
			return Value{}, d.fail(CodeInvalidType, ErrInvalidType, "Map", "Map requires key and value arguments")
		}
		count, err := d.varUInt("RowBinary Map entry count")
		if err != nil {
			return Value{}, err
		}
		if count > d.cfg.MaxArrayElements {
			return Value{}, d.fail(CodeArrayCount, ErrArrayCount, "Map", "declared entry count %d exceeds MaxArrayElements %d", count, d.cfg.MaxArrayElements)
		}
		if err := chargeCount[MapEntry](d.bud, count); err != nil {
			return Value{}, d.fail(CodeBudget, err, "Map", "entry slice exceeds budget")
		}
		entries, err := makeMapEntrySlice(count)
		if err != nil {
			return Value{}, d.fail(CodeBudget, err, "Map", "%v", err)
		}
		for i := range entries {
			key, err := d.decodeRowValue(t.Args[0], depth+1)
			if err != nil {
				return Value{}, err
			}
			value, err := d.decodeRowValue(t.Args[1], depth+1)
			if err != nil {
				return Value{}, err
			}
			entries[i] = MapEntry{Key: key, Value: value}
		}
		return Value{Kind: ValueMap, Map: entries}, nil

	default:
		return Value{}, d.fail(CodeUnsupportedType, ErrUnsupportedType, "RowBinary", "type %s is not supported", t.Name)
	}
}

func numericValue(kind TypeKind, bits uint64) Value {
	switch kind {
	case KindInt8:
		return Value{Kind: ValueInt, I: int64(int8(bits))}
	case KindInt16:
		return Value{Kind: ValueInt, I: int64(int16(uint16(bits)))}
	case KindInt32:
		return Value{Kind: ValueInt, I: int64(int32(uint32(bits)))}
	case KindInt64:
		return Value{Kind: ValueInt, I: int64(bits)}
	case KindFloat32:
		return Value{Kind: ValueFloat, F: float64(math.Float32frombits(uint32(bits)))}
	case KindFloat64:
		return Value{Kind: ValueFloat, F: math.Float64frombits(bits)}
	case KindBool:
		return Value{Kind: ValueUInt, U: bits}
	default:
		return Value{Kind: ValueUInt, U: bits}
	}
}
