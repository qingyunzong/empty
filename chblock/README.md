# chblock

`chblock` is a dependency-free Go 1.22 package for streaming ClickHouse
`Native` and `RowBinary` column blocks through a gateway validation layer.

Canonical import path in this module:

```go
import "prescreen.local/ps-ae45395211/chblock"
```

The module root (`prescreen.local/ps-ae45395211`) also re-exports the same
API as a compatibility alias.

## Safety guarantees

- Strict unsigned LEB128/VarUInt decoding rejects encodings longer than 10
  bytes and a tenth payload bit outside `uint64`; it does not shift malformed
  bits into garbage values.
- Native `LowCardinality` validates the version/flags, dictionary count,
  selected index width, index row count, and every dictionary index. Both the
  current `UInt64` bitfield layout and the legacy VarUInt/width-byte layout
  are supported.
- Native `Array` and `Map` cumulative `UInt64` offsets must be non-decreasing.
  Nested arrays are validated recursively, and the final offset bounds the
  dense child payload.
- Declared row, column, string, dictionary, array, and nesting counts are
  checked before allocation. `Config.MemoryBudget` charges decoded slices and
  parser scratch for each block.
- Chunk delivery is parser-independent: `OneByteReader` feeds one byte per
  underlying read and `ChunkReader` controls chunk size. Tests compare bulk,
  one-byte, and multi-chunk decoding with `reflect.DeepEqual`.
- The library starts no goroutines and uses only stdlib. Concurrent use of
  independent decoders/configs is covered by `go test -race`.

## Native example

```go
package main

import (
	"errors"
	"io"

	"prescreen.local/ps-ae45395211/chblock"
)

func readNative(r io.Reader) (*chblock.Block, error) {
	cfg := chblock.DefaultConfig()
	cfg.MemoryBudget = 32 << 20
	cfg.MaxRows = 100_000
	cfg.MaxDictionarySize = 10_000
	cfg.MaxArrayElements = 1_000_000

	block, err := chblock.DecodeNative(r,
		chblock.WithMemoryBudget(cfg.MemoryBudget),
		chblock.WithMaxRows(cfg.MaxRows),
		chblock.WithMaxDictionarySize(cfg.MaxDictionarySize),
		chblock.WithMaxArrayElements(cfg.MaxArrayElements),
	)
	if err != nil {
		var pe *chblock.ProtocolError
		if errors.As(err, &pe) {
			// pe.Code is one of the stable chblock.Code* values.
			return nil, pe
		}
		return nil, err
	}
	return block, nil
}
```

Use `DecodeNativeTCP` when the bytes include the Native `BlockInfo` prefix.
For newer native TCP revisions that include the per-column custom
serialization presence byte, pass `chblock.WithCustomSerializationHeader()`.
Custom/sparse serialization itself is rejected safely.

For a sequence of Native blocks on one reader:

```go
stream, err := chblock.NewNativeBlockStream(r, chblock.WithMemoryBudget(32<<20))
if err != nil {
	return err
}
for {
	block, err := stream.Next()
	if errors.Is(err, io.EOF) {
		break
	}
	if err != nil {
		return err
	}
	_ = block
}
```

## RowBinary example

Plain `RowBinary` has no type header, so supply the gateway schema:

```go
schema := []chblock.ColumnSpec{
	{Name: "id", Type: "UInt64"},
	{Name: "name", Type: "String"},
	{Name: "tags", Type: "Array(String)"},
	{Name: "nested", Type: "Array(Array(UInt32))"},
	{Name: "status", Type: "LowCardinality(String)"},
}
block, err := chblock.DecodeRowBinary(r, schema, chblock.WithMaxRows(100_000))
```

For `RowBinaryWithNamesAndTypes`, use
`DecodeRowBinaryWithNamesAndTypes(r)`. In RowBinary, `LowCardinality(T)` is
wire-transparent and is decoded as its inner type.

## Encoding and validation helpers

- `EncodeNative` / `EncodeNativeTCP`
- `EncodeRowBinary` / `EncodeRowBinaryWithNamesAndTypes`
- `WriteNative`, `WriteNativeTCP`, `WriteRowBinary`, and
  `WriteRowBinaryWithNamesAndTypes` for streaming output
- `ValidateNative`, `ValidateNativeTCP`, `ValidateRowBinary`, and the
  `*Bytes` variants return a `Report`
- `DecodeFormat` and `ValidateFormat` dispatch by `Format`
- `DecodeVarUInt`, `AppendVarUInt`, and `PutVarUInt` expose the strict
  VarUInt codec directly

The supported type family includes fixed-width integers and floats,
`Bool`, `String`, `FixedString`, common date/UUID aliases, `Nullable`,
`Array`, recursive nested arrays, `LowCardinality`, `Tuple`, and `Map`.
Unsupported types or optional serialization features return a typed error
instead of attempting an unsafe skip.

## Verification

```sh
gofmt -w .
go vet ./...
go test ./... -count=1
go test -race ./... -count=1
go test ./chblock -run='^$' -fuzz=FuzzDecodeStreamsNoPanic -fuzztime=20s
```

The test suite includes byte-at-a-time equivalence, all four target corruption
classes, budget rejection before allocation, concurrent decoders, and
fuzzing of arbitrary malformed streams.
