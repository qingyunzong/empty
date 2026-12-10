package binlog

import (
	"encoding/binary"
	"fmt"
)

func (d *Decoder) decodeRows(ev *RowsEvent, body []byte) error {
	requiredPost := 8
	if ev.Version == RowsV2 {
		requiredPost = 10
	}
	postLen, err := d.postHeaderLength(ev.Type)
	if err != nil {
		return err
	}
	if postLen < requiredPost {
		return fmt.Errorf("%w: %s post-header is %d, need at least %d",
			ErrPostHeaderTable, ev.Type, postLen, requiredPost)
	}
	if len(body) < postLen {
		return fmt.Errorf("%w: rows post-header needs %d bytes, have %d",
			ErrRows, postLen, len(body))
	}

	c := &cursor{b: body}
	tableID, err := c.u48()
	if err != nil {
		return fmt.Errorf("%w: table id: %v", ErrRows, err)
	}
	flags, err := c.u16()
	if err != nil {
		return fmt.Errorf("%w: flags: %v", ErrRows, err)
	}
	if ev.Version == RowsV2 {
		extraLen, err := c.u16()
		if err != nil {
			return fmt.Errorf("%w: extra data length: %v", ErrRows, err)
		}
		extra, err := c.take(int(extraLen))
		if err != nil {
			return fmt.Errorf("%w: extra data: %v", ErrRows, err)
		}
		ev.ExtraData = extra
	}
	if err := c.skip(postLen - requiredPost); err != nil {
		return fmt.Errorf("%w: extra post-header: %v", ErrRows, err)
	}

	columnCount, err := c.packedInt()
	if err != nil {
		return fmt.Errorf("%w: column count: %v", ErrRows, err)
	}
	if columnCount == 0 {
		return fmt.Errorf("%w: zero column count", ErrRows)
	}
	maxCols := d.opts.MaxColumns
	if maxCols <= 0 {
		maxCols = maxColumnCount
	}
	if columnCount > uint64(maxCols) {
		return fmt.Errorf("%w: column count %d exceeds limit %d",
			ErrRows, columnCount, maxCols)
	}
	ncols := int(columnCount)
	bitmapLen := (ncols + 7) / 8
	present, err := c.take(bitmapLen)
	if err != nil {
		return fmt.Errorf("%w: columns-present bitmap: %v", ErrRows, err)
	}
	if err := validateBitmapTail(present, ncols); err != nil {
		return fmt.Errorf("%w: columns-present bitmap: %v", ErrRows, err)
	}
	presentCount := countBits(present, ncols)
	if presentCount == 0 {
		return fmt.Errorf("%w: no present columns", ErrRows)
	}
	var update []byte
	if ev.Kind == RowsUpdate {
		update, err = c.take(bitmapLen)
		if err != nil {
			return fmt.Errorf("%w: update-columns bitmap: %v", ErrRows, err)
		}
		if err := validateBitmapTail(update, ncols); err != nil {
			return fmt.Errorf("%w: update-columns bitmap: %v", ErrRows, err)
		}
		if countBits(update, ncols) == 0 {
			return fmt.Errorf("%w: update bitmap has no columns", ErrRows)
		}
	}

	table := d.tables[tableID]
	if table == nil {
		return fmt.Errorf("%w: table id %d", ErrMissingTableMap, tableID)
	}
	if table.ColumnCount != columnCount {
		return fmt.Errorf("%w: rows column count %d does not match table map %d",
			ErrRows, columnCount, table.ColumnCount)
	}

	ev.TableID = tableID
	ev.Flags = flags
	ev.ColumnCount = ncols
	ev.ColumnsPresent = present
	ev.ColumnsUpdate = update
	ev.Table = table

	if ev.Kind == RowsUpdate {
		for c.remaining() > 0 {
			before, err := d.readRowImage(c, table, present)
			if err != nil {
				return fmt.Errorf("%w: before image: %w", ErrRows, err)
			}
			after, err := d.readRowImage(c, table, update)
			if err != nil {
				return fmt.Errorf("%w: after image: %w", ErrRows, err)
			}
			ev.Updates = append(ev.Updates, UpdateRow{Before: before, After: after})
		}
		return nil
	}

	for c.remaining() > 0 {
		row, err := d.readRowImage(c, table, present)
		if err != nil {
			return fmt.Errorf("%w: row image: %w", ErrRows, err)
		}
		ev.Rows = append(ev.Rows, row)
	}
	return nil
}

func (d *Decoder) readRowImage(c *cursor, table *TableMapEvent, present []byte) (Row, error) {
	presentCount := countBits(present, int(table.ColumnCount))
	nullLen := (presentCount + 7) / 8
	nulls, err := c.take(nullLen)
	if err != nil {
		return Row{}, fmt.Errorf("%w: %w", ErrNullBitmap, err)
	}
	if err := validateBitmapTail(nulls, presentCount); err != nil {
		return Row{}, fmt.Errorf("%w: %w", ErrNullBitmap, err)
	}

	row := Row{
		NullBitmap: nulls,
		Columns:    make([]ColumnValue, 0, presentCount),
	}
	presentIdx := 0
	for colIdx := 0; colIdx < int(table.ColumnCount); colIdx++ {
		if present[colIdx/8]&(1<<uint(colIdx%8)) == 0 {
			continue
		}
		isNull := nulls[presentIdx/8]&(1<<uint(presentIdx%8)) != 0
		if isNull {
			row.Columns = append(row.Columns, ColumnValue{
				Index: colIdx,
				Type:  table.ColumnTypes[colIdx],
				Null:  true,
			})
			presentIdx++
			continue
		}
		start := c.pos()
		data, err := readColumnValue(c, &table.Columns[colIdx])
		if err != nil {
			return Row{}, fmt.Errorf("column %d type %d: %w", colIdx, table.ColumnTypes[colIdx], err)
		}
		row.Columns = append(row.Columns, ColumnValue{
			Index: colIdx,
			Type:  table.ColumnTypes[colIdx],
			Data:  data,
			Raw:   c.b[start:c.pos()],
		})
		presentIdx++
	}
	return row, nil
}

func readColumnValue(c *cursor, col *ColumnMetadata) ([]byte, error) {
	switch col.Type {
	case MYSQL_TYPE_NULL:
		return nil, fmt.Errorf("%w: NULL column has a non-null value", ErrRows)
	case MYSQL_TYPE_TINY, MYSQL_TYPE_YEAR:
		return c.take(1)
	case MYSQL_TYPE_SHORT:
		return c.take(2)
	case MYSQL_TYPE_INT24, MYSQL_TYPE_DATE, MYSQL_TYPE_TIME, MYSQL_TYPE_NEWDATE:
		return c.take(3)
	case MYSQL_TYPE_LONG, MYSQL_TYPE_FLOAT, MYSQL_TYPE_TIMESTAMP:
		return c.take(4)
	case MYSQL_TYPE_LONGLONG, MYSQL_TYPE_DOUBLE, MYSQL_TYPE_DATETIME:
		return c.take(8)
	case MYSQL_TYPE_TIMESTAMP2:
		return c.take(4 + (col.FSP+1)/2)
	case MYSQL_TYPE_DATETIME2:
		return c.take(5 + (col.FSP+1)/2)
	case MYSQL_TYPE_TIME2:
		return c.take(3 + (col.FSP+1)/2)
	case MYSQL_TYPE_BIT:
		if col.Bits < 0 || col.Bits > 64 {
			return nil, fmt.Errorf("%w: BIT width %d", ErrRows, col.Bits)
		}
		return c.take((col.Bits + 7) / 8)
	case MYSQL_TYPE_NEWDECIMAL:
		return c.take(decimalBinarySize(col.Precision, col.Scale))
	case MYSQL_TYPE_DECIMAL:
		return nil, fmt.Errorf("%w: legacy DECIMAL", ErrUnsupportedType)
	case MYSQL_TYPE_VARCHAR, MYSQL_TYPE_VAR_STRING:
		if col.MaxLength > 255 {
			return c.varBytes(2)
		}
		return c.varBytes(1)
	case MYSQL_TYPE_STRING:
		if col.MaxLength > 255 {
			return c.varBytes(2)
		}
		return c.varBytes(1)
	case MYSQL_TYPE_TINY_BLOB, MYSQL_TYPE_MEDIUM_BLOB, MYSQL_TYPE_LONG_BLOB,
		MYSQL_TYPE_BLOB, MYSQL_TYPE_JSON, MYSQL_TYPE_GEOMETRY,
		MYSQL_TYPE_VECTOR:
		prefix := col.PackLength
		if prefix == 0 {
			prefix = 4
		}
		return c.lengthPrefixed(prefix)
	case MYSQL_TYPE_ENUM, MYSQL_TYPE_SET:
		prefix := col.PackLength
		if prefix == 0 {
			prefix = 1
		}
		return c.take(prefix)
	default:
		return nil, fmt.Errorf("%w: column type %d", ErrUnsupportedType, col.Type)
	}
}

func decimalBinarySize(precision, scale int) int {
	if precision <= 0 {
		return 0
	}
	if scale < 0 {
		scale = 0
	}
	if scale > precision {
		scale = precision
	}
	intg := precision - scale
	intg0 := intg / 9
	frac0 := scale / 9
	intg0x := intg - intg0*9
	frac0x := scale - frac0*9
	dig2bytes := [...]int{0, 1, 1, 2, 2, 3, 3, 4, 4, 4}
	return intg0*4 + dig2bytes[intg0x] + frac0*4 + dig2bytes[frac0x]
}

func countBits(bitmap []byte, n int) int {
	count := 0
	for i := 0; i < n; i++ {
		if bitmap[i/8]&(1<<uint(i%8)) != 0 {
			count++
		}
	}
	return count
}

func validateBitmapTail(bitmap []byte, n int) error {
	if n < 0 {
		return fmt.Errorf("%w: negative bit count", ErrNullBitmap)
	}
	need := (n + 7) / 8
	if len(bitmap) < need {
		return fmt.Errorf("%w: need %d bytes, have %d", ErrNullBitmap, need, len(bitmap))
	}
	for i := n; i < len(bitmap)*8; i++ {
		if bitmap[i/8]&(1<<uint(i%8)) != 0 {
			return fmt.Errorf("%w: bit %d beyond %d is set", ErrNullBitmap, i, n)
		}
	}
	return nil
}

// Uint64 decodes the common fixed-width unsigned integer column types.
func (v ColumnValue) Uint64() (uint64, error) {
	if v.Null {
		return 0, fmt.Errorf("binlog: column %d is NULL", v.Index)
	}
	switch len(v.Data) {
	case 1:
		return uint64(v.Data[0]), nil
	case 2:
		return uint64(binary.LittleEndian.Uint16(v.Data)), nil
	case 3:
		return uint64(v.Data[0]) | uint64(v.Data[1])<<8 | uint64(v.Data[2])<<16, nil
	case 4:
		return uint64(binary.LittleEndian.Uint32(v.Data)), nil
	case 8:
		return binary.LittleEndian.Uint64(v.Data), nil
	default:
		return 0, fmt.Errorf("binlog: column %d has %d bytes, not an integer", v.Index, len(v.Data))
	}
}

// Int64 decodes signed integer column types.
func (v ColumnValue) Int64() (int64, error) {
	u, err := v.Uint64()
	if err != nil {
		return 0, err
	}
	switch len(v.Data) {
	case 1:
		return int64(int8(u)), nil
	case 2:
		return int64(int16(u)), nil
	case 3:
		if u&0x800000 != 0 {
			u |= ^uint64(0xffffff)
		}
		return int64(u), nil
	case 4:
		return int64(int32(u)), nil
	case 8:
		return int64(u), nil
	default:
		return 0, fmt.Errorf("binlog: column %d has %d bytes, not an integer", v.Index, len(v.Data))
	}
}

// String returns a string copy of a textual column value.
func (v ColumnValue) String() string {
	if v.Null {
		return ""
	}
	return string(v.Data)
}
