package chblock_test

import (
	"bytes"
	"testing"

	ch "prescreen.local/ps-ae45395211/chblock"
)

func FuzzDecodeVarUInt(f *testing.F) {
	f.Add([]byte{0x00})
	f.Add([]byte{0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x01})
	f.Add(bytes.Repeat([]byte{0xff}, 11))
	f.Fuzz(func(t *testing.T, data []byte) {
		_, _, _ = ch.DecodeVarUInt(data)
	})
}

func FuzzDecodeStreamsNoPanic(f *testing.F) {
	nativeData, err := ch.EncodeNative(sampleBlock())
	if err != nil {
		f.Fatal(err)
	}
	rowData, err := ch.EncodeRowBinary(sampleBlock())
	if err != nil {
		f.Fatal(err)
	}
	schema := schemaFromBlock(sampleBlock())
	f.Add(nativeData)
	f.Add(rowData)
	f.Add([]byte{0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x02})

	options := []ch.Option{
		ch.WithMemoryBudget(1 << 20),
		ch.WithMaxRows(64),
		ch.WithMaxColumns(8),
		ch.WithMaxNameLength(64),
		ch.WithMaxTypeLength(256),
		ch.WithMaxStringBytes(1024),
		ch.WithMaxDictionarySize(64),
		ch.WithMaxArrayElements(128),
		ch.WithMaxNestingDepth(8),
		ch.WithReaderBufferSize(32),
	}
	f.Fuzz(func(t *testing.T, data []byte) {
		_, _ = ch.DecodeNative(bytes.NewReader(data), options...)
		_, _ = ch.DecodeNativeTCP(bytes.NewReader(data), options...)
		_, _ = ch.DecodeRowBinary(bytes.NewReader(data), schema, options...)
		_, _ = ch.DecodeRowBinaryWithNamesAndTypes(bytes.NewReader(data), options...)
		_, _ = ch.DecodeNative(&ch.OneByteReader{R: bytes.NewReader(data)}, options...)
	})
}
