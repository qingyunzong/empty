package binlog

import (
	"fmt"
)

const maxColumnCount = 4096

func (d *Decoder) decodeTableMap(ev *TableMapEvent, body []byte) error {
	postLen, err := d.postHeaderLength(TABLE_MAP_EVENT)
	if err != nil {
		return err
	}
	if postLen < 8 {
		return fmt.Errorf("%w: table map post-header is %d, need at least 8",
			ErrPostHeaderTable, postLen)
	}
	c := &cursor{b: body}
	if len(body) < postLen {
		return fmt.Errorf("%w: table map post-header needs %d bytes, have %d",
			ErrTableMap, postLen, len(body))
	}
	tableID, err := c.u48()
	if err != nil {
		return fmt.Errorf("%w: table id: %v", ErrTableMap, err)
	}
	flags, err := c.u16()
	if err != nil {
		return fmt.Errorf("%w: flags: %v", ErrTableMap, err)
	}
	if err := c.skip(postLen - 8); err != nil {
		return fmt.Errorf("%w: extra post-header: %v", ErrTableMap, err)
	}

	schemaLen, err := c.u8()
	if err != nil {
		return fmt.Errorf("%w: schema length: %v", ErrTableMap, err)
	}
	schema, err := c.take(int(schemaLen))
	if err != nil {
		return fmt.Errorf("%w: schema name: %v", ErrTableMap, err)
	}
	if b, err := c.u8(); err != nil {
		return fmt.Errorf("%w: schema terminator: %v", ErrTableMap, err)
	} else if b != 0 {
		return fmt.Errorf("%w: schema name is not NUL terminated", ErrTableMap)
	}
	tableLen, err := c.u8()
	if err != nil {
		return fmt.Errorf("%w: table length: %v", ErrTableMap, err)
	}
	table, err := c.take(int(tableLen))
	if err != nil {
		return fmt.Errorf("%w: table name: %v", ErrTableMap, err)
	}
	if b, err := c.u8(); err != nil {
		return fmt.Errorf("%w: table terminator: %v", ErrTableMap, err)
	} else if b != 0 {
		return fmt.Errorf("%w: table name is not NUL terminated", ErrTableMap)
	}

	columnCount, err := c.packedInt()
	if err != nil {
		return fmt.Errorf("%w: column count: %v", ErrTableMap, err)
	}
	if columnCount == 0 {
		return fmt.Errorf("%w: zero columns", ErrTableMap)
	}
	maxCols := d.opts.MaxColumns
	if maxCols <= 0 {
		maxCols = maxColumnCount
	}
	if columnCount > uint64(maxCols) {
		return fmt.Errorf("%w: column count %d exceeds limit %d",
			ErrTableMap, columnCount, maxCols)
	}
	count := int(columnCount)
	types, err := c.take(count)
	if err != nil {
		return fmt.Errorf("%w: column types: %v", ErrTableMap, err)
	}
	metadataLen, err := c.packedInt()
	if err != nil {
		return fmt.Errorf("%w: metadata length: %v", ErrTableMap, err)
	}
	if metadataLen > uint64(c.remaining()) {
		return fmt.Errorf("%w: metadata length %d exceeds %d remaining bytes",
			ErrColumnMetadata, metadataLen, c.remaining())
	}
	metadata, err := c.take(int(metadataLen))
	if err != nil {
		return fmt.Errorf("%w: metadata: %v", ErrColumnMetadata, err)
	}
	columns, err := parseColumnMetadata(types, metadata)
	if err != nil {
		return err
	}

	bitmapLen := (count + 7) / 8
	var nullBitmap, optional []byte
	if rest := c.remaining(); rest > 0 {
		if rest < bitmapLen {
			return fmt.Errorf("%w: null bitmap needs %d bytes, have %d",
				ErrTableMap, bitmapLen, rest)
		}
		nullBitmap, err = c.take(bitmapLen)
		if err != nil {
			return fmt.Errorf("%w: null bitmap: %v", ErrTableMap, err)
		}
		if c.remaining() > 0 {
			optional, err = c.take(c.remaining())
			if err != nil {
				return fmt.Errorf("%w: optional metadata: %v", ErrTableMap, err)
			}
		}
	}

	ev.TableID = tableID
	ev.Flags = flags
	ev.Database = string(schema)
	ev.Table = string(table)
	ev.ColumnCount = columnCount
	ev.ColumnTypes = types
	ev.Columns = columns
	ev.NullBitmap = nullBitmap
	ev.OptionalMetadata = optional
	return nil
}

func parseColumnMetadata(types, metadata []byte) ([]ColumnMetadata, error) {
	columns, err := parseColumnMetadataWithSizes(types, metadata, columnMetadataSize)
	if err == nil {
		return columns, nil
	}
	// MySQL 5.7/8.0 deployments differ on whether JSON carries one
	// pack-length metadata byte. Accept both encodings; the row decoder uses
	// a fixed 4-byte length when no metadata was present.
	for _, t := range types {
		if t == MYSQL_TYPE_JSON {
			alt := columnMetadataSize
			alt[MYSQL_TYPE_JSON] = 0
			if columns, altErr := parseColumnMetadataWithSizes(types, metadata, alt); altErr == nil {
				return columns, nil
			}
			break
		}
	}
	return nil, err
}

func parseColumnMetadataWithSizes(types, metadata []byte, sizes [256]int8) ([]ColumnMetadata, error) {
	columns := make([]ColumnMetadata, len(types))
	off := 0
	for i, t := range types {
		n := int(sizes[t])
		if n < 0 {
			return nil, fmt.Errorf("%w: type %d at column %d", ErrUnsupportedType, t, i)
		}
		if off+n > len(metadata) {
			return nil, fmt.Errorf("%w: column %d type %d needs %d metadata bytes, %d remain",
				ErrColumnMetadata, i, t, n, len(metadata)-off)
		}
		col := ColumnMetadata{Type: t, Raw: metadata[off : off+n]}
		off += n
		switch t {
		case MYSQL_TYPE_VARCHAR, MYSQL_TYPE_VAR_STRING:
			col.MaxLength = int(col.Raw[0]) | int(col.Raw[1])<<8
		case MYSQL_TYPE_STRING:
			// The high bits of the real-type byte carry the upper bits of
			// CHAR widths above 255.
			col.MaxLength = int(col.Raw[1])
			if col.Raw[0]&0x30 != 0x30 {
				col.MaxLength |= int((col.Raw[0]&0x30)^0x30) << 4
			}
		case MYSQL_TYPE_BIT:
			col.Bits = int(col.Raw[0]) + int(col.Raw[1])*8
		case MYSQL_TYPE_NEWDECIMAL:
			col.Precision = int(col.Raw[0])
			col.Scale = int(col.Raw[1])
			if col.Precision > 65 || col.Scale > 30 || col.Scale > col.Precision {
				return nil, fmt.Errorf("%w: invalid decimal precision/scale %d/%d at column %d",
					ErrColumnMetadata, col.Precision, col.Scale, i)
			}
		case MYSQL_TYPE_ENUM, MYSQL_TYPE_SET:
			col.PackLength = int(col.Raw[1])
			if col.PackLength == 0 {
				col.PackLength = 1
			}
			if col.PackLength > 8 {
				return nil, fmt.Errorf("%w: enum/set pack length %d at column %d",
					ErrColumnMetadata, col.PackLength, i)
			}
		case MYSQL_TYPE_TINY_BLOB, MYSQL_TYPE_MEDIUM_BLOB, MYSQL_TYPE_LONG_BLOB,
			MYSQL_TYPE_BLOB, MYSQL_TYPE_JSON, MYSQL_TYPE_GEOMETRY,
			MYSQL_TYPE_VECTOR:
			// JSON may omit its metadata byte on some server versions.
			if len(col.Raw) == 0 {
				col.PackLength = 4
				break
			}
			col.PackLength = int(col.Raw[0])
			if col.PackLength < 1 || col.PackLength > 4 {
				return nil, fmt.Errorf("%w: blob pack length %d at column %d",
					ErrColumnMetadata, col.PackLength, i)
			}
		case MYSQL_TYPE_TIMESTAMP2, MYSQL_TYPE_DATETIME2, MYSQL_TYPE_TIME2:
			col.FSP = int(col.Raw[0])
			if col.FSP > 6 {
				return nil, fmt.Errorf("%w: fractional seconds precision %d at column %d",
					ErrColumnMetadata, col.FSP, i)
			}
		}
		columns[i] = col
	}
	if off != len(metadata) {
		return nil, fmt.Errorf("%w: %d trailing metadata bytes after %d columns",
			ErrColumnMetadata, len(metadata)-off, len(types))
	}
	return columns, nil
}

// Nullable reports the nullability hint from the table-map null bitmap.
func (e *TableMapEvent) Nullable(index int) bool {
	if index < 0 || index/8 >= len(e.NullBitmap) {
		return true
	}
	return e.NullBitmap[index/8]&(1<<uint(index%8)) != 0
}
