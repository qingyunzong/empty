package chblock

import (
	"bytes"
	"io"
)

// EncodeRowBinary encodes b as schema-driven RowBinary without a header.
func EncodeRowBinary(b *Block, opts ...Option) ([]byte, error) {
	var buf bytes.Buffer
	if err := WriteRowBinary(&buf, b, opts...); err != nil {
		return nil, err
	}
	return buf.Bytes(), nil
}

// EncodeRowBinaryWithNamesAndTypes encodes the RowBinaryWithNamesAndTypes header.
func EncodeRowBinaryWithNamesAndTypes(b *Block, opts ...Option) ([]byte, error) {
	var buf bytes.Buffer
	if err := WriteRowBinaryWithNamesAndTypes(&buf, b, opts...); err != nil {
		return nil, err
	}
	return buf.Bytes(), nil
}

// WriteRowBinary writes schema-driven RowBinary values to w.
func WriteRowBinary(w io.Writer, b *Block, opts ...Option) error {
	cfg, err := resolveConfig(opts)
	if err != nil {
		return err
	}
	tis, err := normalizeBlockForEncode(b, cfg)
	if err != nil {
		return err
	}
	ww := newWireWriter(w)
	writeRowBinaryHeader(ww, b, false)
	writeRowBinaryRows(ww, b, tis, cfg)
	if ww.err != nil {
		return encodeError("WriteRowBinary", ww.err)
	}
	return nil
}

// WriteRowBinaryWithNamesAndTypes writes the name/type header and RowBinary rows.
func WriteRowBinaryWithNamesAndTypes(w io.Writer, b *Block, opts ...Option) error {
	cfg, err := resolveConfig(opts)
	if err != nil {
		return err
	}
	tis, err := normalizeBlockForEncode(b, cfg)
	if err != nil {
		return err
	}
	ww := newWireWriter(w)
	writeRowBinaryHeader(ww, b, true)
	writeRowBinaryRows(ww, b, tis, cfg)
	if ww.err != nil {
		return encodeError("WriteRowBinaryWithNamesAndTypes", ww.err)
	}
	return nil
}

func writeRowBinaryHeader(ww *wireWriter, b *Block, withHeader bool) {
	if !withHeader {
		return
	}
	ww.writeVarUInt(uint64(len(b.Columns)))
	for i := range b.Columns {
		ww.writeString(b.Columns[i].Name)
		ww.writeString(b.Columns[i].Type)
	}
}

func writeRowBinaryRows(ww *wireWriter, b *Block, tis []*TypeInfo, cfg Config) {
	for row := uint64(0); row < b.Rows; row++ {
		for i := range b.Columns {
			if ww.err != nil {
				return
			}
			writeRowValue(ww, tis[i], b.Columns[i].Values[row], cfg, 0)
		}
	}
}

func writeRowValue(ww *wireWriter, t *TypeInfo, v Value, cfg Config, depth int) {
	if ww.err != nil {
		return
	}
	if t == nil {
		ww.err = &ProtocolError{Code: CodeEncode, Err: ErrEncode, Message: "nil type"}
		return
	}
	if depth > cfg.MaxNestingDepth {
		ww.err = ErrNestingTooDeep
		return
	}
	switch t.Kind {
	case KindNothing:
		return

	case KindNullable:
		if len(t.Args) != 1 {
			ww.err = ErrInvalidType
			return
		}
		if v.Null {
			ww.writeByte(1)
			return
		}
		ww.writeByte(0)
		writeRowValue(ww, t.Args[0], v, cfg, depth+1)

	case KindLowCardinality:
		if len(t.Args) != 1 {
			ww.err = ErrInvalidType
			return
		}
		writeRowValue(ww, t.Args[0], v, cfg, depth+1)

	case KindString:
		ww.writeString(v.Text)

	case KindFixedString:
		width := t.Fixed
		if width <= 0 {
			width = 16
		}
		if len(v.Raw) == width {
			ww.write(v.Raw)
			return
		}
		text := []byte(v.Text)
		if len(text) > width {
			ww.err = &ProtocolError{Code: CodeEncode, Err: ErrEncode, Message: "FixedString value too long"}
			return
		}
		padded := make([]byte, width)
		copy(padded, text)
		ww.write(padded)

	case KindUInt8, KindUInt16, KindUInt32, KindUInt64, KindBool,
		KindInt8, KindInt16, KindInt32, KindInt64, KindFloat32, KindFloat64:
		ww.writeUintLE(numericBits(t.Kind, v), fixedWidth(t.Kind))

	case KindUInt128, KindUInt256, KindInt128, KindInt256:
		width := fixedWidth(t.Kind)
		if len(v.Raw) != width {
			ww.err = &ProtocolError{Code: CodeEncode, Err: ErrEncode, Message: "wide integer raw bytes have wrong width"}
			return
		}
		ww.write(v.Raw)

	case KindArray:
		if len(t.Args) != 1 {
			ww.err = ErrInvalidType
			return
		}
		if uint64(len(v.Array)) > cfg.MaxArrayElements {
			ww.err = ErrArrayCount
			return
		}
		ww.writeVarUInt(uint64(len(v.Array)))
		for _, element := range v.Array {
			writeRowValue(ww, t.Args[0], element, cfg, depth+1)
			if ww.err != nil {
				return
			}
		}

	case KindTuple:
		if len(v.Tuple) != len(t.Args) {
			ww.err = &ProtocolError{Code: CodeEncode, Err: ErrEncode, Message: "Tuple arity mismatch"}
			return
		}
		for i, arg := range t.Args {
			writeRowValue(ww, arg, v.Tuple[i], cfg, depth+1)
			if ww.err != nil {
				return
			}
		}

	case KindMap:
		if len(t.Args) != 2 {
			ww.err = ErrInvalidType
			return
		}
		if uint64(len(v.Map)) > cfg.MaxArrayElements {
			ww.err = ErrArrayCount
			return
		}
		ww.writeVarUInt(uint64(len(v.Map)))
		for _, entry := range v.Map {
			writeRowValue(ww, t.Args[0], entry.Key, cfg, depth+1)
			if ww.err != nil {
				return
			}
			writeRowValue(ww, t.Args[1], entry.Value, cfg, depth+1)
			if ww.err != nil {
				return
			}
		}

	default:
		ww.err = &ProtocolError{Code: CodeUnsupportedType, Err: ErrUnsupportedType, Message: "RowBinary encoding type " + t.Name + " is not supported"}
	}
}
