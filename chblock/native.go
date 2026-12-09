package chblock

import (
	"io"
	"math"
)

// DecodeNative decodes a ClickHouse Native block without the TCP BlockInfo prefix.
// It is safe to feed the source one byte at a time through OneByteReader.
func DecodeNative(r io.Reader, opts ...Option) (*Block, error) {
	cfg, err := resolveConfig(opts)
	if err != nil {
		return nil, err
	}
	d, err := newDecoder(r, cfg, FormatNative)
	if err != nil {
		return nil, err
	}
	return d.decodeNative(false)
}

// DecodeNativeTCP decodes a Native block whose prefix includes BlockInfo.
func DecodeNativeTCP(r io.Reader, opts ...Option) (*Block, error) {
	cfg, err := resolveConfig(opts)
	if err != nil {
		return nil, err
	}
	d, err := newDecoder(r, cfg, FormatNativeTCP)
	if err != nil {
		return nil, err
	}
	return d.decodeNative(true)
}

// DecodeNativeWithConfig uses an already normalized or partially populated Config.
func DecodeNativeWithConfig(r io.Reader, cfg Config, withBlockInfo bool) (*Block, error) {
	cfg, err := cfg.Normalize()
	if err != nil {
		return nil, err
	}
	format := FormatNative
	if withBlockInfo {
		format = FormatNativeTCP
	}
	d, err := newDecoder(r, cfg, format)
	if err != nil {
		return nil, err
	}
	return d.decodeNative(withBlockInfo)
}

func (d *decoder) decodeNative(withBlockInfo bool) (*Block, error) {
	var info BlockInfo
	if withBlockInfo {
		var err error
		info, err = d.blockInfo()
		if err != nil {
			return nil, err
		}
	}

	columnCount, err := d.varUInt("block column count")
	if err != nil {
		return nil, err
	}
	if columnCount > d.cfg.MaxColumns {
		return nil, d.fail(CodeTooManyColumns, ErrTooManyColumns, "block header", "column count %d exceeds MaxColumns %d", columnCount, d.cfg.MaxColumns)
	}
	if err := chargeCount[Column](d.bud, columnCount); err != nil {
		return nil, d.fail(CodeBudget, err, "block header", "column slice exceeds memory budget")
	}
	columnCountInt, err := intFromCount(columnCount)
	if err != nil {
		return nil, d.fail(CodeBudget, err, "block header", "column count does not fit Go int")
	}

	rowCount, err := d.varUInt("block row count")
	if err != nil {
		return nil, err
	}
	if rowCount > d.cfg.MaxRows {
		return nil, d.fail(CodeTooManyRows, ErrTooManyRows, "block header", "declared row count %d exceeds MaxRows %d; no row slice is allocated", rowCount, d.cfg.MaxRows)
	}

	block := &Block{Format: d.format, Info: info, Rows: rowCount}
	block.Columns = make([]Column, columnCountInt)
	for i := range block.Columns {
		name, err := d.boundedString(int64(d.cfg.MaxNameLength), "column name")
		if err != nil {
			return nil, err
		}
		typeText, err := d.boundedString(int64(d.cfg.MaxTypeLength), "column type")
		if err != nil {
			return nil, err
		}
		typeInfo, err := parseType(typeText)
		if err != nil {
			return nil, annotateColumn(err, name, string(d.format))
		}
		if d.cfg.CustomSerializationHeader {
			hasCustom, flagErr := d.boolByte("custom serialization flag")
			if flagErr != nil {
				return nil, annotateColumn(flagErr, name, string(d.format))
			}
			if hasCustom {
				customErr := d.fail(CodeUnsupportedType, ErrUnsupportedType, "custom serialization", "custom/sparse serialization metadata is not supported by this validation package")
				return nil, annotateColumn(customErr, name, string(d.format))
			}
		}
		col, err := d.decodeNativePayload(typeInfo, rowCount, 0)
		if err != nil {
			return nil, annotateColumn(err, name, string(d.format))
		}
		col.Name = name
		col.Type = typeText
		col.TypeInfo = typeInfo
		col.Rows = rowCount
		block.Columns[i] = col
	}
	block.BytesRead = d.q.offset
	return block, nil
}

func (d *decoder) decodeNativePayload(t *TypeInfo, rows uint64, depth int) (Column, error) {
	if t == nil {
		return Column{}, d.fail(CodeInvalidType, ErrInvalidType, "type", "nil type")
	}
	if depth > d.cfg.MaxNestingDepth {
		return Column{}, d.fail(CodeNestingTooDeep, ErrNestingTooDeep, "type", "nesting depth %d exceeds %d", depth, d.cfg.MaxNestingDepth)
	}
	col := Column{Type: t.Raw, TypeInfo: t, Rows: rows}

	switch t.Kind {
	case KindNothing:
		if err := chargeCount[Value](d.bud, rows); err != nil {
			return col, d.fail(CodeBudget, err, "Nothing column", "values exceed budget")
		}
		values, err := makeValueSlice(rows)
		if err != nil {
			return col, d.fail(CodeBudget, err, "Nothing column", "%v", err)
		}
		for i := range values {
			values[i] = Value{Kind: ValueNull, Null: true}
		}
		col.Values = values
		return col, nil

	case KindString:
		values, err := d.decodeStringColumn(rows, "String")
		if err != nil {
			return col, err
		}
		col.Values = values
		return col, nil

	case KindFixedString:
		width := t.Fixed
		if width <= 0 {
			width = 16
		}
		values, err := d.decodeRawColumn(rows, width, "FixedString")
		if err != nil {
			return col, err
		}
		col.Values = values
		return col, nil

	case KindUInt8, KindUInt16, KindUInt32, KindUInt64, KindBool,
		KindInt8, KindInt16, KindInt32, KindInt64,
		KindFloat32, KindFloat64:
		width := fixedWidth(t.Kind)
		values, err := d.decodeNumericColumn(t, rows, width)
		if err != nil {
			return col, err
		}
		col.Values = values
		return col, nil

	case KindUInt128, KindUInt256, KindInt128, KindInt256:
		width := fixedWidth(t.Kind)
		values, err := d.decodeRawColumn(rows, width, t.Name)
		if err != nil {
			return col, err
		}
		col.Values = values
		return col, nil

	case KindArray:
		return d.decodeNativeArray(t, rows, depth)
	case KindNullable:
		return d.decodeNativeNullable(t, rows, depth)
	case KindLowCardinality:
		return d.decodeNativeLowCardinality(t, rows, depth)
	case KindTuple:
		return d.decodeNativeTuple(t, rows, depth)
	case KindMap:
		return d.decodeNativeMap(t, rows, depth)
	default:
		return col, d.fail(CodeUnsupportedType, ErrUnsupportedType, "column data", "Native type %s is not supported", t.Name)
	}
}

func makeValueSlice(rows uint64) ([]Value, error) {
	n, err := intFromCount(rows)
	if err != nil {
		return nil, err
	}
	return make([]Value, n), nil
}

func (d *decoder) decodeStringColumn(rows uint64, stage string) ([]Value, error) {
	if err := chargeCount[Value](d.bud, rows); err != nil {
		return nil, d.fail(CodeBudget, err, stage, "value slice exceeds budget")
	}
	values, err := makeValueSlice(rows)
	if err != nil {
		return nil, d.fail(CodeBudget, err, stage, "%v", err)
	}
	for i := range values {
		text, err := d.boundedString(d.cfg.MaxStringBytes, stage)
		if err != nil {
			return nil, err
		}
		values[i] = Value{Kind: ValueText, Text: text}
	}
	return values, nil
}

func (d *decoder) decodeNumericColumn(t *TypeInfo, rows uint64, width int) ([]Value, error) {
	if err := chargeCount[Value](d.bud, rows); err != nil {
		return nil, d.fail(CodeBudget, err, t.Name, "value slice exceeds budget")
	}
	values, err := makeValueSlice(rows)
	if err != nil {
		return nil, d.fail(CodeBudget, err, t.Name, "%v", err)
	}
	for i := range values {
		bits, err := d.fixedUint(width, t.Name)
		if err != nil {
			return nil, err
		}
		switch t.Kind {
		case KindInt8:
			values[i] = Value{Kind: ValueInt, I: int64(int8(bits))}
		case KindInt16:
			values[i] = Value{Kind: ValueInt, I: int64(int16(uint16(bits)))}
		case KindInt32:
			values[i] = Value{Kind: ValueInt, I: int64(int32(uint32(bits)))}
		case KindInt64:
			values[i] = Value{Kind: ValueInt, I: int64(bits)}
		case KindFloat32:
			values[i] = Value{Kind: ValueFloat, F: float64(math.Float32frombits(uint32(bits)))}
		case KindFloat64:
			values[i] = Value{Kind: ValueFloat, F: math.Float64frombits(bits)}
		case KindBool:
			values[i] = Value{Kind: ValueUInt, U: bits}
		default:
			values[i] = Value{Kind: ValueUInt, U: bits}
		}
	}
	return values, nil
}

func (d *decoder) decodeRawColumn(rows uint64, width int, stage string) ([]Value, error) {
	if width <= 0 || width > 64 {
		return nil, d.fail(CodeInvalidType, ErrInvalidType, stage, "invalid raw width %d", width)
	}
	byteCount, err := multiplyCountWidth(rows, uint64(width))
	if err != nil {
		return nil, d.fail(CodeBudget, err, stage, "raw payload size overflows")
	}
	raw, err := d.readBytes(byteCount, stage)
	if err != nil {
		return nil, err
	}
	if err := chargeCount[Value](d.bud, rows); err != nil {
		return nil, d.fail(CodeBudget, err, stage, "value slice exceeds budget")
	}
	values, err := makeValueSlice(rows)
	if err != nil {
		return nil, d.fail(CodeBudget, err, stage, "%v", err)
	}
	for i := range values {
		start := i * width
		values[i] = Value{Kind: ValueBytes, Raw: raw[start : start+width]}
	}
	return values, nil
}

func multiplyCountWidth(count, width uint64) (uint64, error) {
	if count == 0 || width == 0 {
		return 0, nil
	}
	if count > uint64(math.MaxInt64)/width {
		return 0, ErrBudgetExceeded
	}
	return count * width, nil
}

func (d *decoder) readNativeOffsets(rows uint64, stage string) ([]uint64, uint64, error) {
	if rows > d.cfg.MaxArrayElements {
		return nil, 0, d.fail(CodeArrayCount, ErrArrayCount, stage, "offset row count %d exceeds MaxArrayElements %d", rows, d.cfg.MaxArrayElements)
	}
	if err := chargeCount[uint64](d.bud, rows); err != nil {
		return nil, 0, d.fail(CodeBudget, err, stage, "offset slice exceeds budget")
	}
	offsets, err := makeUint64Slice(rows)
	if err != nil {
		return nil, 0, d.fail(CodeBudget, err, stage, "%v", err)
	}
	var previous uint64
	for i := range offsets {
		offset, err := d.fixedUint(8, stage+" offset")
		if err != nil {
			return nil, 0, err
		}
		if uint64(i) > 0 && offset < previous {
			return nil, 0, d.fail(CodeArrayOffset, ErrArrayOffset, stage, "offset at row %d is %d, previous offset is %d; offsets must be non-decreasing", i, offset, previous)
		}
		if offset > d.cfg.MaxArrayElements {
			return nil, 0, d.fail(CodeArrayCount, ErrArrayCount, stage, "cumulative offset %d exceeds MaxArrayElements %d", offset, d.cfg.MaxArrayElements)
		}
		offsets[i] = offset
		previous = offset
	}
	var total uint64
	if rows > 0 {
		total = offsets[rows-1]
	}
	if total > d.cfg.MaxArrayElements {
		return nil, 0, d.fail(CodeArrayCount, ErrArrayCount, stage, "total nested elements %d exceeds MaxArrayElements %d", total, d.cfg.MaxArrayElements)
	}
	return offsets, total, nil
}

func makeUint64Slice(rows uint64) ([]uint64, error) {
	n, err := intFromCount(rows)
	if err != nil {
		return nil, err
	}
	return make([]uint64, n), nil
}

func (d *decoder) decodeNativeArray(t *TypeInfo, rows uint64, depth int) (Column, error) {
	if len(t.Args) != 1 {
		return Column{}, d.fail(CodeInvalidType, ErrInvalidType, "Array type", "Array requires exactly one argument")
	}
	col := Column{Type: t.Raw, TypeInfo: t, Rows: rows}
	offsets, total, err := d.readNativeOffsets(rows, "Array("+t.Args[0].Name+")")
	if err != nil {
		return col, err
	}
	child, err := d.decodeNativePayload(t.Args[0], total, depth+1)
	if err != nil {
		return col, err
	}
	col.Offsets = offsets
	col.Children = []*Column{&child}

	if err := chargeCount[Value](d.bud, rows); err != nil {
		return col, d.fail(CodeBudget, err, "Array values", "row values exceed budget")
	}
	values, err := makeValueSlice(rows)
	if err != nil {
		return col, d.fail(CodeBudget, err, "Array values", "%v", err)
	}
	for i := range values {
		start := uint64(0)
		if i > 0 {
			start = offsets[i-1]
		}
		end := offsets[i]
		if end > uint64(len(child.Values)) {
			return col, d.fail(CodeArrayOffset, ErrArrayOffset, "Array row "+itoa(i), "offset end %d exceeds decoded child length %d", end, len(child.Values))
		}
		values[i] = Value{Kind: ValueArray, Array: child.Values[start:end]}
	}
	col.Values = values
	return col, nil
}

func (d *decoder) decodeNativeNullable(t *TypeInfo, rows uint64, depth int) (Column, error) {
	if len(t.Args) != 1 {
		return Column{}, d.fail(CodeInvalidType, ErrInvalidType, "Nullable type", "Nullable requires exactly one argument")
	}
	col := Column{Type: t.Raw, TypeInfo: t, Rows: rows}
	if err := chargeCount[byte](d.bud, rows); err != nil {
		return col, d.fail(CodeBudget, err, "Nullable mask", "mask exceeds budget")
	}
	mask := make([]byte, rows)
	if err := d.q.readFull(mask); err != nil {
		return col, d.fail(CodeTruncated, ErrTruncated, "Nullable mask", "reading null mask: %v", err)
	}
	inner, err := d.decodeNativePayload(t.Args[0], rows, depth+1)
	if err != nil {
		return col, err
	}
	col.NullMask = mask
	col.Children = []*Column{&inner}
	if err := chargeCount[Value](d.bud, rows); err != nil {
		return col, d.fail(CodeBudget, err, "Nullable values", "values exceed budget")
	}
	values, err := makeValueSlice(rows)
	if err != nil {
		return col, d.fail(CodeBudget, err, "Nullable values", "%v", err)
	}
	for i := range values {
		if mask[i] != 0 {
			values[i] = Value{Kind: ValueNull, Null: true}
			continue
		}
		if i >= len(inner.Values) {
			return col, d.fail(CodeTruncated, ErrTruncated, "Nullable values", "inner column has fewer than %d values", rows)
		}
		values[i] = inner.Values[i]
	}
	col.Values = values
	return col, nil
}

func (d *decoder) decodeNativeTuple(t *TypeInfo, rows uint64, depth int) (Column, error) {
	if len(t.Args) == 0 {
		return Column{}, d.fail(CodeInvalidType, ErrInvalidType, "Tuple type", "Tuple requires at least one argument")
	}
	col := Column{Type: t.Raw, TypeInfo: t, Rows: rows}
	arity := uint64(len(t.Args))
	flatCount, err := multiplyCountWidth(rows, arity)
	if err != nil {
		return col, d.fail(CodeBudget, err, "Tuple values", "tuple count overflows")
	}
	if err := chargeCount[Value](d.bud, flatCount); err != nil {
		return col, d.fail(CodeBudget, err, "Tuple values", "flat tuple values exceed budget")
	}
	flat, err := makeValueSlice(flatCount)
	if err != nil {
		return col, d.fail(CodeBudget, err, "Tuple values", "%v", err)
	}
	children := make([]Column, len(t.Args))
	for j, arg := range t.Args {
		child, err := d.decodeNativePayload(arg, rows, depth+1)
		if err != nil {
			return col, err
		}
		children[j] = child
		for i := 0; i < len(child.Values); i++ {
			flat[uint64(i)*arity+uint64(j)] = child.Values[i]
		}
	}
	col.Children = make([]*Column, len(children))
	for j := range children {
		col.Children[j] = &children[j]
	}
	if err := chargeCount[Value](d.bud, rows); err != nil {
		return col, d.fail(CodeBudget, err, "Tuple rows", "row values exceed budget")
	}
	values, err := makeValueSlice(rows)
	if err != nil {
		return col, d.fail(CodeBudget, err, "Tuple rows", "%v", err)
	}
	for i := range values {
		start := uint64(i) * arity
		values[i] = Value{Kind: ValueTuple, Tuple: flat[start : start+arity]}
	}
	col.Values = values
	return col, nil
}

func (d *decoder) decodeNativeMap(t *TypeInfo, rows uint64, depth int) (Column, error) {
	if len(t.Args) != 2 {
		return Column{}, d.fail(CodeInvalidType, ErrInvalidType, "Map type", "Map requires key and value arguments")
	}
	col := Column{Type: t.Raw, TypeInfo: t, Rows: rows}
	offsets, total, err := d.readNativeOffsets(rows, "Map")
	if err != nil {
		return col, err
	}
	keys, err := d.decodeNativePayload(t.Args[0], total, depth+1)
	if err != nil {
		return col, err
	}
	valuesCol, err := d.decodeNativePayload(t.Args[1], total, depth+1)
	if err != nil {
		return col, err
	}
	if err := chargeCount[MapEntry](d.bud, total); err != nil {
		return col, d.fail(CodeBudget, err, "Map entries", "entries exceed budget")
	}
	entries, err := makeMapEntrySlice(total)
	if err != nil {
		return col, d.fail(CodeBudget, err, "Map entries", "%v", err)
	}
	for i := range entries {
		if i >= len(keys.Values) || i >= len(valuesCol.Values) {
			return col, d.fail(CodeTruncated, ErrTruncated, "Map", "key/value payload shorter than offset total")
		}
		entries[i] = MapEntry{Key: keys.Values[i], Value: valuesCol.Values[i]}
	}
	col.Offsets = offsets
	col.Children = []*Column{&keys, &valuesCol}
	if err := chargeCount[Value](d.bud, rows); err != nil {
		return col, d.fail(CodeBudget, err, "Map rows", "row values exceed budget")
	}
	rowValues, err := makeValueSlice(rows)
	if err != nil {
		return col, d.fail(CodeBudget, err, "Map rows", "%v", err)
	}
	for i := range rowValues {
		start := uint64(0)
		if i > 0 {
			start = offsets[i-1]
		}
		end := offsets[i]
		if end > uint64(len(entries)) {
			return col, d.fail(CodeArrayOffset, ErrArrayOffset, "Map row "+itoa(i), "offset end exceeds map entries")
		}
		rowValues[i] = Value{Kind: ValueMap, Map: entries[start:end]}
	}
	col.Values = rowValues
	return col, nil
}

func makeMapEntrySlice(rows uint64) ([]MapEntry, error) {
	n, err := intFromCount(rows)
	if err != nil {
		return nil, err
	}
	return make([]MapEntry, n), nil
}

func itoa(i int) string {
	if i == 0 {
		return "0"
	}
	var buf [20]byte
	pos := len(buf)
	for i > 0 {
		pos--
		buf[pos] = byte('0' + i%10)
		i /= 10
	}
	return string(buf[pos:])
}
