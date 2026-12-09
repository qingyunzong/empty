package chblock

import (
	"math"
)

func writeNativeColumn(ww *wireWriter, col *Column, t *TypeInfo, cfg Config, depth int) {
	if t.Kind == KindLowCardinality {
		writeNativeLowCardinality(ww, t, col.Values, cfg, depth)
		return
	}
	writeNativeColumnar(ww, t, col.Values, cfg, depth)
}

func writeNativeColumnar(ww *wireWriter, t *TypeInfo, values []Value, cfg Config, depth int) {
	if t == nil {
		ww.err = ErrInvalidType
		return
	}
	if depth > cfg.MaxNestingDepth {
		ww.err = ErrNestingTooDeep
		return
	}
	switch t.Kind {
	case KindNothing:
		return

	case KindString:
		for _, v := range values {
			ww.writeString(v.Text)
		}

	case KindFixedString:
		width := t.Fixed
		if width <= 0 {
			width = 16
		}
		for _, v := range values {
			if len(v.Raw) == width {
				ww.write(v.Raw)
				continue
			}
			text := []byte(v.Text)
			if len(text) > width {
				ww.err = &ProtocolError{Code: CodeEncode, Err: ErrEncode, Message: "FixedString value exceeds declared width"}
				return
			}
			padded := make([]byte, width)
			copy(padded, text)
			ww.write(padded)
		}

	case KindUInt8, KindUInt16, KindUInt32, KindUInt64, KindBool,
		KindInt8, KindInt16, KindInt32, KindInt64, KindFloat32, KindFloat64:
		width := fixedWidth(t.Kind)
		for _, v := range values {
			ww.writeUintLE(numericBits(t.Kind, v), width)
		}

	case KindUInt128, KindUInt256, KindInt128, KindInt256:
		width := fixedWidth(t.Kind)
		for _, v := range values {
			if len(v.Raw) != width {
				ww.err = &ProtocolError{Code: CodeEncode, Err: ErrEncode, Message: "wide integer raw bytes have wrong width"}
				return
			}
			ww.write(v.Raw)
		}

	case KindArray:
		if len(t.Args) != 1 {
			ww.err = ErrInvalidType
			return
		}
		var offset uint64
		for _, v := range values {
			offset += uint64(len(v.Array))
			ww.writeUintLE(offset, 8)
		}
		flat := make([]Value, 0, offset)
		for _, v := range values {
			flat = append(flat, v.Array...)
		}
		writeNativeColumnar(ww, t.Args[0], flat, cfg, depth+1)

	case KindNullable:
		if len(t.Args) != 1 {
			ww.err = ErrInvalidType
			return
		}
		innerValues := make([]Value, len(values))
		for i, v := range values {
			if v.Null {
				ww.writeByte(1)
				innerValues[i] = zeroValue(t.Args[0])
			} else {
				ww.writeByte(0)
				innerValues[i] = v
			}
		}
		writeNativeColumnar(ww, t.Args[0], innerValues, cfg, depth+1)

	case KindTuple:
		if len(t.Args) == 0 {
			ww.err = ErrInvalidType
			return
		}
		components := make([][]Value, len(t.Args))
		for _, v := range values {
			if len(v.Tuple) != len(t.Args) {
				ww.err = &ProtocolError{Code: CodeEncode, Err: ErrEncode, Message: "Tuple value arity mismatch"}
				return
			}
			for j := range t.Args {
				components[j] = append(components[j], v.Tuple[j])
			}
		}
		for j, arg := range t.Args {
			writeNativeColumnar(ww, arg, components[j], cfg, depth+1)
		}

	case KindMap:
		if len(t.Args) != 2 {
			ww.err = ErrInvalidType
			return
		}
		var offset uint64
		for _, v := range values {
			offset += uint64(len(v.Map))
			ww.writeUintLE(offset, 8)
		}
		keys := make([]Value, 0, offset)
		mapValues := make([]Value, 0, offset)
		for _, v := range values {
			for _, entry := range v.Map {
				keys = append(keys, entry.Key)
				mapValues = append(mapValues, entry.Value)
			}
		}
		writeNativeColumnar(ww, t.Args[0], keys, cfg, depth+1)
		writeNativeColumnar(ww, t.Args[1], mapValues, cfg, depth+1)

	case KindLowCardinality:
		writeNativeLowCardinality(ww, t, values, cfg, depth)

	default:
		ww.err = &ProtocolError{Code: CodeUnsupportedType, Err: ErrUnsupportedType, Message: "encoding type " + t.Name + " is not supported"}
	}
}

func numericBits(kind TypeKind, v Value) uint64 {
	switch kind {
	case KindInt8, KindInt16, KindInt32, KindInt64:
		return uint64(v.I)
	case KindFloat32:
		return uint64(math.Float32bits(float32(v.F)))
	case KindFloat64:
		return math.Float64bits(v.F)
	default:
		return v.U
	}
}

func zeroValue(t *TypeInfo) Value {
	if t == nil {
		return Value{Kind: ValueNull, Null: true}
	}
	switch t.Kind {
	case KindString:
		return Value{Kind: ValueText}
	case KindFixedString:
		width := t.Fixed
		if width <= 0 {
			width = 16
		}
		return Value{Kind: ValueBytes, Raw: make([]byte, width)}
	case KindArray:
		return Value{Kind: ValueArray, Array: []Value{}}
	case KindTuple:
		tuple := make([]Value, len(t.Args))
		for i, arg := range t.Args {
			tuple[i] = zeroValue(arg)
		}
		return Value{Kind: ValueTuple, Tuple: tuple}
	case KindMap:
		return Value{Kind: ValueMap, Map: []MapEntry{}}
	case KindNullable:
		if len(t.Args) == 1 {
			return zeroValue(t.Args[0])
		}
		return Value{Kind: ValueNull, Null: true}
	case KindNothing:
		return Value{Kind: ValueNull, Null: true}
	default:
		if width := fixedWidth(t.Kind); width > 8 {
			return Value{Kind: ValueBytes, Raw: make([]byte, width)}
		}
		if t.Kind == KindFloat32 || t.Kind == KindFloat64 {
			return Value{Kind: ValueFloat}
		}
		if t.Kind >= KindInt8 && t.Kind <= KindInt64 {
			return Value{Kind: ValueInt}
		}
		return Value{Kind: ValueUInt}
	}
}
