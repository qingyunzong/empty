package chblock

// decodeNativeLowCardinality dispatches the supported dictionary wire dialect.
func (d *decoder) decodeNativeLowCardinality(t *TypeInfo, rows uint64, depth int) (Column, error) {
	if len(t.Args) != 1 {
		return Column{}, d.fail(CodeInvalidType, ErrInvalidType, "LowCardinality type", "LowCardinality requires one argument")
	}
	if d.cfg.LCDialect == LCDialectLegacy {
		return d.decodeNativeLCLegacy(t, rows, depth)
	}
	return d.decodeNativeLCCurrent(t, rows, depth)
}

func lcDictionaryType(t *TypeInfo) (*TypeInfo, bool, error) {
	inner := t.Args[0]
	nullable := inner.Kind == KindNullable
	dictionaryType := inner
	if nullable {
		if len(inner.Args) != 1 {
			return nil, false, &ProtocolError{Code: CodeInvalidType, Err: ErrInvalidType, Message: "Nullable inside LowCardinality requires one argument"}
		}
		dictionaryType = inner.Args[0]
	}
	return dictionaryType, nullable, nil
}

func (d *decoder) decodeNativeLCCurrent(t *TypeInfo, rows uint64, depth int) (Column, error) {
	dictionaryType, nullable, err := lcDictionaryType(t)
	if err != nil {
		return Column{}, err
	}
	col := Column{Type: t.Raw, TypeInfo: t, Rows: rows}

	version, err := d.fixedUint(8, "LowCardinality version")
	if err != nil {
		return col, err
	}
	if version != 1 {
		return col, d.fail(CodeLowCardinalityVersion, ErrLowCardinalityVersion, "LowCardinality", "version prefix is %d, expected 1", version)
	}

	flags, err := d.fixedUint(8, "LowCardinality IndexesSerializationType")
	if err != nil {
		return col, err
	}
	col.Flags = flags
	width, ok := indexWidthFromCode(flags)
	if !ok || flags&^uint64(0xff) != 0 {
		return col, d.fail(CodeLowCardinalityFlags, ErrLowCardinalityFlags, "LowCardinality", "unsupported IndexesSerializationType bitfield %#x", flags)
	}

	dictionaryCount, err := d.fixedUint(8, "LowCardinality dictionary count")
	if err != nil {
		return col, err
	}
	if dictionaryCount > d.cfg.MaxDictionarySize {
		return col, d.fail(CodeBudget, ErrBudgetExceeded, "LowCardinality dictionary", "dictionary size %d exceeds MaxDictionarySize %d; allocation refused", dictionaryCount, d.cfg.MaxDictionarySize)
	}
	if !dictionaryFitsIndex(dictionaryCount, width) {
		return col, d.fail(CodeLowCardinalityWidth, ErrLowCardinalityWidth, "LowCardinality", "dictionary has %d keys but index width %d bytes can address only %d entries", dictionaryCount, width, indexCapacity(width))
	}

	dictionary, err := d.decodeNativePayload(dictionaryType, dictionaryCount, depth+1)
	if err != nil {
		return col, err
	}

	indexRows, err := d.fixedUint(8, "LowCardinality index row count")
	if err != nil {
		return col, err
	}
	if indexRows != rows {
		return col, d.fail(CodeLowCardinalityRows, ErrLowCardinalityRows, "LowCardinality", "index count %d does not match block rows %d", indexRows, rows)
	}
	indexes, err := d.readLCIndexes(indexRows, width, dictionaryCount)
	if err != nil {
		return col, err
	}

	col.Dictionary = dictionary.Values
	col.Indexes = indexes
	col.IndexWidth = width
	col.Children = []*Column{&dictionary}
	if err := chargeCount[Value](d.bud, rows); err != nil {
		return col, d.fail(CodeBudget, err, "LowCardinality values", "expanded values exceed budget")
	}
	values, err := makeValueSlice(rows)
	if err != nil {
		return col, d.fail(CodeBudget, err, "LowCardinality values", "%v", err)
	}
	for i, index := range indexes {
		value := dictionary.Values[index]
		if nullable && index == 0 {
			value = Value{Kind: ValueNull, Null: true}
		}
		values[i] = value
	}
	col.Values = values
	return col, nil
}

func (d *decoder) decodeNativeLCLegacy(t *TypeInfo, rows uint64, depth int) (Column, error) {
	dictionaryType, nullable, err := lcDictionaryType(t)
	if err != nil {
		return Column{}, err
	}
	col := Column{Type: t.Raw, TypeInfo: t, Rows: rows}

	version, err := d.fixedUint(8, "LowCardinality version")
	if err != nil {
		return col, err
	}
	if version != 1 {
		return col, d.fail(CodeLowCardinalityVersion, ErrLowCardinalityVersion, "LowCardinality", "version prefix is %d, expected 1", version)
	}

	indexRows, err := d.varUInt("legacy LowCardinality index row count")
	if err != nil {
		return col, err
	}
	if indexRows != rows {
		return col, d.fail(CodeLowCardinalityRows, ErrLowCardinalityRows, "LowCardinality", "index count %d does not match block rows %d", indexRows, rows)
	}
	widthByte, err := d.q.ReadByte()
	if err != nil {
		return col, d.fail(CodeTruncated, ErrTruncated, "LowCardinality index width", "reading width: %v", err)
	}
	width := int(widthByte)
	if width != 1 && width != 2 && width != 4 && width != 8 {
		return col, d.fail(CodeLowCardinalityFlags, ErrLowCardinalityFlags, "LowCardinality", "legacy index width must be 1, 2, 4 or 8 bytes, got %d", width)
	}
	indexes, err := d.readLCIndexes(indexRows, width, 0)
	if err != nil {
		return col, err
	}

	dictionaryCount, err := d.varUInt("legacy LowCardinality dictionary count")
	if err != nil {
		return col, err
	}
	if dictionaryCount > d.cfg.MaxDictionarySize {
		return col, d.fail(CodeBudget, ErrBudgetExceeded, "LowCardinality dictionary", "dictionary size %d exceeds MaxDictionarySize %d", dictionaryCount, d.cfg.MaxDictionarySize)
	}
	if !dictionaryFitsIndex(dictionaryCount, width) {
		return col, d.fail(CodeLowCardinalityWidth, ErrLowCardinalityWidth, "LowCardinality", "dictionary has %d keys but index width %d bytes can address only %d entries", dictionaryCount, width, indexCapacity(width))
	}
	dictionary, err := d.decodeNativePayload(dictionaryType, dictionaryCount, depth+1)
	if err != nil {
		return col, err
	}
	for _, index := range indexes {
		if index >= dictionaryCount {
			return col, d.fail(CodeLowCardinalityIndex, ErrLowCardinalityIndex, "LowCardinality", "index %d references dictionary size %d", index, dictionaryCount)
		}
	}

	col.Dictionary = dictionary.Values
	col.Indexes = indexes
	col.IndexWidth = width
	col.Flags = uint64(width)
	col.Children = []*Column{&dictionary}
	if err := chargeCount[Value](d.bud, rows); err != nil {
		return col, d.fail(CodeBudget, err, "LowCardinality values", "expanded values exceed budget")
	}
	values, err := makeValueSlice(rows)
	if err != nil {
		return col, d.fail(CodeBudget, err, "LowCardinality values", "%v", err)
	}
	for i, index := range indexes {
		value := dictionary.Values[index]
		if nullable && index == 0 {
			value = Value{Kind: ValueNull, Null: true}
		}
		values[i] = value
	}
	col.Values = values
	return col, nil
}

func (d *decoder) readLCIndexes(count uint64, width int, dictionaryCount uint64) ([]uint64, error) {
	if err := chargeCount[uint64](d.bud, count); err != nil {
		return nil, d.fail(CodeBudget, err, "LowCardinality indexes", "index slice exceeds budget")
	}
	indexes, err := makeUint64Slice(count)
	if err != nil {
		return nil, d.fail(CodeBudget, err, "LowCardinality indexes", "%v", err)
	}
	for i := range indexes {
		index, err := d.fixedUint(width, "LowCardinality index")
		if err != nil {
			return nil, err
		}
		if dictionaryCount != 0 && index >= dictionaryCount {
			return nil, d.fail(CodeLowCardinalityIndex, ErrLowCardinalityIndex, "LowCardinality", "index %d at row %d references dictionary size %d", index, i, dictionaryCount)
		}
		indexes[i] = index
	}
	return indexes, nil
}

func indexCapacity(width int) uint64 {
	switch width {
	case 1:
		return 1 << 8
	case 2:
		return 1 << 16
	case 4:
		return 1 << 32
	case 8:
		return ^uint64(0)
	default:
		return 0
	}
}
