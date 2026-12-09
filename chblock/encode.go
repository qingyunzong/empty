package chblock

import (
	"bytes"
	"encoding/binary"
	"fmt"
	"io"
)

type wireWriter struct {
	w     io.Writer
	err   error
	bytes int64
}

func newWireWriter(w io.Writer) *wireWriter {
	return &wireWriter{w: w}
}

func (ww *wireWriter) write(p []byte) {
	if ww.err != nil || len(p) == 0 {
		return
	}
	n, err := ww.w.Write(p)
	ww.bytes += int64(n)
	if err != nil {
		ww.err = err
		return
	}
	if n != len(p) {
		ww.err = io.ErrShortWrite
	}
}

func (ww *wireWriter) writeByte(b byte) {
	ww.write([]byte{b})
}

func (ww *wireWriter) writeVarUInt(v uint64) {
	var buf [MaxVarUIntBytes]byte
	n := binary.PutUvarint(buf[:], v)
	ww.write(buf[:n])
}

func (ww *wireWriter) writeUintLE(v uint64, width int) {
	var buf [8]byte
	binary.LittleEndian.PutUint64(buf[:], v)
	ww.write(buf[:width])
}

func (ww *wireWriter) writeString(s string) {
	ww.writeVarUInt(uint64(len(s)))
	ww.write([]byte(s))
}

func encodeError(stage string, err error) error {
	if err == nil {
		return nil
	}
	if pe, ok := AsProtocolError(err); ok {
		if pe.Code == CodeOK {
			pe.Code = CodeEncode
		}
		if pe.Stage == "" {
			pe.Stage = stage
		}
		return pe
	}
	return &ProtocolError{Code: CodeEncode, Stage: stage, Err: err, Message: err.Error()}
}

func normalizeBlockForEncode(b *Block, cfg Config) ([]*TypeInfo, error) {
	if b == nil {
		return nil, &ProtocolError{Code: CodeEncode, Err: ErrEncode, Message: "nil block"}
	}
	if uint64(len(b.Columns)) > cfg.MaxColumns {
		return nil, &ProtocolError{Code: CodeTooManyColumns, Err: ErrTooManyColumns, Message: "block has more columns than Config.MaxColumns"}
	}
	rowCount := b.Rows
	typeInfos := make([]*TypeInfo, len(b.Columns))
	for i := range b.Columns {
		col := &b.Columns[i]
		ti := col.TypeInfo
		if ti == nil {
			parsed, err := parseType(col.Type)
			if err != nil {
				return nil, annotateColumn(err, col.Name, string(b.Format))
			}
			ti = parsed
			col.TypeInfo = parsed
		}
		typeInfos[i] = ti
		if rowCount == 0 && uint64(len(col.Values)) > 0 {
			rowCount = uint64(len(col.Values))
		}
	}
	for i := range b.Columns {
		col := &b.Columns[i]
		if uint64(len(col.Values)) != rowCount {
			return nil, &ProtocolError{Code: CodeEncode, Err: ErrEncode, Column: col.Name, Message: fmt.Sprintf("column has %d values but block declares %d rows", len(col.Values), rowCount)}
		}
	}
	b.Rows = rowCount
	return typeInfos, nil
}

// EncodeNative encodes b as Native without BlockInfo and returns the bytes.
func EncodeNative(b *Block, opts ...Option) ([]byte, error) {
	var buf bytes.Buffer
	if err := WriteNative(&buf, b, opts...); err != nil {
		return nil, err
	}
	return buf.Bytes(), nil
}

// EncodeNativeTCP encodes b with a Native BlockInfo prefix.
func EncodeNativeTCP(b *Block, opts ...Option) ([]byte, error) {
	var buf bytes.Buffer
	if err := WriteNativeTCP(&buf, b, opts...); err != nil {
		return nil, err
	}
	return buf.Bytes(), nil
}

// WriteNative writes a Native block without BlockInfo to w.
func WriteNative(w io.Writer, b *Block, opts ...Option) error {
	cfg, err := resolveConfig(opts)
	if err != nil {
		return err
	}
	tis, err := normalizeBlockForEncode(b, cfg)
	if err != nil {
		return err
	}
	ww := newWireWriter(w)
	writeNativeHeader(ww, b, cfg, tis, false)
	if ww.err != nil {
		return encodeError("WriteNative", ww.err)
	}
	return nil
}

// WriteNativeTCP writes a Native block with BlockInfo to w.
func WriteNativeTCP(w io.Writer, b *Block, opts ...Option) error {
	cfg, err := resolveConfig(opts)
	if err != nil {
		return err
	}
	tis, err := normalizeBlockForEncode(b, cfg)
	if err != nil {
		return err
	}
	ww := newWireWriter(w)
	writeNativeHeader(ww, b, cfg, tis, true)
	if ww.err != nil {
		return encodeError("WriteNativeTCP", ww.err)
	}
	return nil
}

func writeNativeHeader(ww *wireWriter, b *Block, cfg Config, tis []*TypeInfo, withInfo bool) {
	if withInfo {
		writeBlockInfo(ww, b.Info)
	}
	ww.writeVarUInt(uint64(len(b.Columns)))
	ww.writeVarUInt(b.Rows)
	for i := range b.Columns {
		col := &b.Columns[i]
		ww.writeString(col.Name)
		ww.writeString(col.Type)
		writeNativeColumn(ww, col, tis[i], cfg, 0)
	}
}

func writeBlockInfo(ww *wireWriter, info BlockInfo) {
	ww.writeVarUInt(1)
	if info.Overflows {
		ww.writeByte(1)
	} else {
		ww.writeByte(0)
	}
	ww.writeVarUInt(2)
	ww.writeUintLE(uint64(info.Bucket), 4)
	if len(info.OutOfOrderBuckets) > 0 {
		ww.writeVarUInt(3)
		ww.writeVarUInt(uint64(len(info.OutOfOrderBuckets)))
		for _, bucket := range info.OutOfOrderBuckets {
			ww.writeUintLE(uint64(bucket), 4)
		}
	}
	ww.writeVarUInt(0)
}
