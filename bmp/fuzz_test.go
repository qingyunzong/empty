package bmp_test

import (
	"testing"

	"prescreen.local/ps-6b62ba2d85/bmp"
)

// FuzzParseMessage exercises both one-shot parsing and streaming framing on
// arbitrary bytes. A panic or unexpected runtime crash fails the fuzz run.
func FuzzParseMessage(f *testing.F) {
	f.Add([]byte{3, 0, 0, 0, 14, 4, 0, 0, 0, 4, 't', 'e', 's', 't'})
	f.Add(mustEncode(f, mixedMessages(f)[5]))
	f.Add([]byte{2, 0, 0, 0, 6, 0})

	f.Fuzz(func(t *testing.T, data []byte) {
		_, _ = bmp.ParseMessage(data)

		chunkResult := decodeAll(bmp.NewChunkReader([][]byte{data}))
		_ = chunkResult

		byteResult := decodeAll(&byteAtReader{data: data})
		_ = byteResult
	})
}
