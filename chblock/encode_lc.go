package chblock

import (
	"bytes"
)

type lcRepresentation struct {
	dictionary []Value
	indexes    []uint64
	width      int
	dictType   *TypeInfo
	nullable   bool
}

func writeNativeLowCardinality(ww *wireWriter, t *TypeInfo, values []Value, cfg Config, depth int) {
	rep, err := buildLowCardinality(t, values, cfg)
	if err != nil {
		ww.err = err
		return
	}
	if cfg.LCDialect == LCDialectLegacy {
		ww.writeUintLE(1, 8)
		ww.writeVarUInt(uint64(len(rep.indexes)))
		ww.writeByte(byte(rep.width))
		for _, index := range rep.indexes {
			ww.writeUintLE(index, rep.width)
		}
		ww.writeVarUInt(uint64(len(rep.dictionary)))
		writeNativeColumnar(ww, rep.dictType, rep.dictionary, cfg, depth+1)
		return
	}
	code, ok := indexWidthCode(rep.width)
	if !ok {
		ww.err = &ProtocolError{Code: CodeLowCardinalityWidth, Err: ErrLowCardinalityWidth, Message: "cannot choose LowCardinality index width"}
		return
	}
	ww.writeUintLE(1, 8)
	ww.writeUintLE(code, 8)
	ww.writeUintLE(uint64(len(rep.dictionary)), 8)
	writeNativeColumnar(ww, rep.dictType, rep.dictionary, cfg, depth+1)
	if ww.err != nil {
		return
	}
	ww.writeUintLE(uint64(len(rep.indexes)), 8)
	for _, index := range rep.indexes {
		ww.writeUintLE(index, rep.width)
	}
}

func buildLowCardinality(t *TypeInfo, values []Value, cfg Config) (*lcRepresentation, error) {
	if len(t.Args) != 1 {
		return nil, &ProtocolError{Code: CodeEncode, Err: ErrEncode, Message: "LowCardinality requires one argument"}
	}
	inner := t.Args[0]
	nullable := inner.Kind == KindNullable
	dictType := inner
	if nullable {
		if len(inner.Args) != 1 {
			return nil, &ProtocolError{Code: CodeEncode, Err: ErrEncode, Message: "Nullable inside LowCardinality requires one argument"}
		}
		dictType = inner.Args[0]
	}
	rep := &lcRepresentation{dictType: dictType, nullable: nullable}
	defaultValue := zeroValue(dictType)
	rep.dictionary = []Value{defaultValue}
	keyToIndex := make(map[string]uint64)
	keyToIndex[lcValueKey(dictType, defaultValue, cfg)] = 0
	rep.indexes = make([]uint64, 0, len(values))

	for _, value := range values {
		if nullable && value.Null {
			rep.indexes = append(rep.indexes, 0)
			continue
		}
		key := lcValueKey(dictType, value, cfg)
		if index, ok := keyToIndex[key]; ok {
			rep.indexes = append(rep.indexes, index)
			continue
		}
		index := uint64(len(rep.dictionary))
		if index > cfg.MaxDictionarySize {
			return nil, &ProtocolError{Code: CodeBudget, Err: ErrBudgetExceeded, Message: "LowCardinality dictionary exceeds MaxDictionarySize while encoding"}
		}
		rep.dictionary = append(rep.dictionary, value)
		keyToIndex[key] = index
		rep.indexes = append(rep.indexes, index)
	}
	rep.width = minimalIndexWidth(len(rep.dictionary))
	if !dictionaryFitsIndex(uint64(len(rep.dictionary)), rep.width) {
		return nil, &ProtocolError{Code: CodeLowCardinalityWidth, Err: ErrLowCardinalityWidth, Message: "encoded dictionary does not fit selected index width"}
	}
	return rep, nil
}

func minimalIndexWidth(dictionaryCount int) int {
	switch {
	case dictionaryCount <= 1<<8:
		return 1
	case dictionaryCount <= 1<<16:
		return 2
	case dictionaryCount <= 1<<32:
		return 4
	default:
		return 8
	}
}

// lcValueKey uses the deterministic RowBinary value encoding as a semantic
// dictionary key. It is only an in-memory dedup key, not a wire format.
func lcValueKey(t *TypeInfo, value Value, cfg Config) string {
	var buf bytes.Buffer
	ww := newWireWriter(&buf)
	writeRowValue(ww, t, value, cfg, 0)
	if ww.err != nil {
		return "key-error:" + ww.err.Error()
	}
	return string(buf.Bytes())
}
