package sbe_test

import (
	"bytes"
	"encoding/binary"
	"errors"
	"fmt"
	"math"
	"testing"

	"prescreen.local/ps-877bc5ccb7/sbe"
)

func minimalMarketFrame(t *testing.T) []byte {
	t.Helper()
	snapshot := &sbe.MarketSnapshot{
		Sequence:    1,
		TimestampNs: 2,
		SymbolID:    9,
		State:       1,
		Flags:       0x01,
		Symbol:      []byte("AAPL"),
		BookCount:   1,
	}
	snapshot.Books[0] = sbe.MarketBook{
		ID:         11,
		LastPrice:  100,
		LastSize:   200,
		Flags:      0x02,
		Name:       []byte("BID"),
		LevelCount: 1,
		Levels:     [sbe.MarketMaxLevels]sbe.QuoteLevel{{Price: 100, Size: 200}},
	}
	return mustEncodeMarket(t, snapshot)
}

func marketOffsets(t *testing.T, frame []byte) map[string]int {
	t.Helper()
	template := sbe.MarketSchema.Templates[sbe.MarketTemplateID]
	rootGroup := template.Groups[0]
	levelGroup := rootGroup.Groups[0]
	rootDim := sbe.HeaderSize + rootGroup.HeaderOffset
	bookStart := sbe.HeaderSize + template.RootBlockLength
	levelDim := bookStart + levelGroup.HeaderOffset
	nameLength := bookStart + rootGroup.BlockLength + levelGroup.BlockLength
	symbolLength := len(frame) - 4 - len("AAPL")
	return map[string]int{
		"rootBlock":    0,
		"template":     2,
		"schema":       4,
		"version":      6,
		"rootDim":      rootDim,
		"rootCount":    rootDim + 2,
		"bookBlock":    rootDim,
		"bookStart":    bookStart,
		"levelDim":     levelDim,
		"levelCount":   levelDim + 2,
		"levelBlock":   levelDim,
		"nameLength":   nameLength,
		"symbolLength": symbolLength,
	}
}

func assertRejectedByAllPaths(t *testing.T, bad []byte, want error) {
	t.Helper()
	_, sliceErr := sbe.VerifyFrame(bad, sbe.MarketSchema)
	if !errors.Is(sliceErr, want) {
		t.Fatalf("VerifyFrame error=%v, want wraps %v", sliceErr, want)
	}
	var violation *sbe.Violation
	if errors.As(sliceErr, &violation) && violation.Offset < 0 {
		t.Fatalf("negative violation offset: %+v", violation)
	}

	if _, decodeErr := sbe.DecodeMarket(bad); decodeErr == nil {
		t.Fatal("DecodeMarket accepted malicious frame")
	} else if !errors.Is(decodeErr, want) {
		t.Fatalf("DecodeMarket error=%v, want wraps %v", decodeErr, want)
	}

	streamDecoder := sbe.NewStreamDecoder(bytes.NewReader(bad), sbe.MarketSchema)
	_, streamErr := streamDecoder.VerifyNext()
	if streamErr == nil {
		t.Fatal("StreamDecoder accepted malicious frame")
	}
	if !streamRejectionMatches(streamErr, want) {
		t.Fatalf("StreamDecoder error=%v, want rejection related to %v", streamErr, want)
	}

	chunkDecoder := sbe.NewStreamDecoder(&chunkReader{data: bad, size: 1}, sbe.MarketSchema)
	if _, chunkErr := chunkDecoder.VerifyNext(); chunkErr == nil {
		t.Fatal("1-byte chunk StreamDecoder accepted malicious frame")
	} else if !streamRejectionMatches(chunkErr, want) {
		t.Fatalf("1-byte chunk StreamDecoder error=%v, want rejection related to %v", chunkErr, want)
	}
}

func streamRejectionMatches(err error, want error) bool {
	if errors.Is(err, want) {
		return true
	}
	// An io.Reader has no declared outer frame length. A forged count or
	// variable length is ultimately rejected while reading beyond the actual
	// bytes, and that EOF is represented as ErrTruncated.
	return errors.Is(err, sbe.ErrTruncated) ||
		errors.Is(err, sbe.ErrDimension) ||
		errors.Is(err, sbe.ErrVarData) ||
		errors.Is(err, sbe.ErrBlockLength) ||
		errors.Is(err, sbe.ErrOverflow) ||
		errors.Is(err, sbe.ErrSchema)
}

func TestMarketAttackMatrix(t *testing.T) {
	base := minimalMarketFrame(t)
	offsets := marketOffsets(t, base)

	cases := []struct {
		name   string
		mutate func([]byte, map[string]int)
		want   error
	}{
		{
			name: "root block shorter than contract",
			mutate: func(b []byte, o map[string]int) {
				binary.LittleEndian.PutUint16(b[o["rootBlock"]:], sbe.MarketRootBlock-1)
			},
			want: sbe.ErrBlockLength,
		},
		{
			name: "root block longer than contract",
			mutate: func(b []byte, o map[string]int) {
				binary.LittleEndian.PutUint16(b[o["rootBlock"]:], sbe.MarketRootBlock+1)
			},
			want: sbe.ErrBlockLength,
		},
		{
			name: "unknown template",
			mutate: func(b []byte, o map[string]int) {
				binary.LittleEndian.PutUint16(b[o["template"]:], 999)
			},
			want: sbe.ErrSchema,
		},
		{
			name: "wrong schema id",
			mutate: func(b []byte, o map[string]int) {
				binary.LittleEndian.PutUint16(b[o["schema"]:], 9999)
			},
			want: sbe.ErrSchema,
		},
		{
			name: "wrong schema version",
			mutate: func(b []byte, o map[string]int) {
				binary.LittleEndian.PutUint16(b[o["version"]:], 2)
			},
			want: sbe.ErrSchema,
		},
		{
			name: "forged huge top group count",
			mutate: func(b []byte, o map[string]int) {
				binary.LittleEndian.PutUint16(b[o["rootCount"]:], math.MaxUint16)
			},
			want: sbe.ErrDimension,
		},
		{
			name: "top group block length conflict",
			mutate: func(b []byte, o map[string]int) {
				binary.LittleEndian.PutUint16(b[o["bookBlock"]:], 0)
			},
			want: sbe.ErrBlockLength,
		},
		{
			name: "forged huge nested level count",
			mutate: func(b []byte, o map[string]int) {
				binary.LittleEndian.PutUint16(b[o["levelCount"]:], math.MaxUint16)
			},
			want: sbe.ErrDimension,
		},
		{
			name: "nested level block length conflict",
			mutate: func(b []byte, o map[string]int) {
				binary.LittleEndian.PutUint16(b[o["levelBlock"]:], sbe.MarketLevelBlock+1)
			},
			want: sbe.ErrBlockLength,
		},
		{
			name: "book variable length beyond frame",
			mutate: func(b []byte, o map[string]int) {
				binary.LittleEndian.PutUint16(b[o["nameLength"]:], math.MaxUint16)
			},
			want: sbe.ErrVarData,
		},
		{
			name: "book variable length modest overrun",
			mutate: func(b []byte, o map[string]int) {
				binary.LittleEndian.PutUint16(b[o["nameLength"]:], 128)
			},
			want: sbe.ErrVarData,
		},
		{
			name: "root symbol length beyond frame",
			mutate: func(b []byte, o map[string]int) {
				binary.LittleEndian.PutUint32(b[o["symbolLength"]:], math.MaxUint32)
			},
			want: sbe.ErrVarData,
		},
		{
			name: "root symbol length modest overrun",
			mutate: func(b []byte, o map[string]int) {
				binary.LittleEndian.PutUint32(b[o["symbolLength"]:], 4096)
			},
			want: sbe.ErrVarData,
		},
	}

	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			bad := append([]byte(nil), base...)
			tc.mutate(bad, offsets)
			assertRejectedByAllPaths(t, bad, tc.want)
		})
	}
}

func TestEveryPrefixOfValidFrameIsRejected(t *testing.T) {
	base := minimalMarketFrame(t)
	for length := 0; length < len(base); length++ {
		prefix := base[:length]
		_, err := sbe.VerifyFrame(prefix, sbe.MarketSchema)
		if err == nil {
			t.Fatalf("prefix length %d was accepted", length)
		}
		decoder := sbe.NewStreamDecoder(bytes.NewReader(prefix), sbe.MarketSchema)
		if _, err := decoder.VerifyNext(); err == nil {
			t.Fatalf("stream prefix length %d was accepted", length)
		}
	}

	withTrailing := append(append([]byte(nil), base...), 0xEE)
	if _, err := sbe.VerifyExact(withTrailing, sbe.MarketSchema); !errors.Is(err, sbe.ErrTrailing) {
		t.Fatalf("trailing error=%v want ErrTrailing", err)
	}
	span, err := sbe.VerifyFrame(withTrailing, sbe.MarketSchema)
	if err != nil || span.End != len(base) {
		t.Fatalf("VerifyFrame should stop at frame end: span=%+v err=%v", span, err)
	}
}

func TestDeepWidth32NestedGroupsAndForgedCount(t *testing.T) {
	const depth = 8
	schema := buildDeepSchema(t, depth)
	root := buildDeepNode(depth)
	frame, err := sbe.AppendNode(nil, schema, deepTemplateID, root)
	if err != nil {
		t.Fatalf("encode deep schema: %v", err)
	}
	if _, err := sbe.VerifyExact(frame, schema); err != nil {
		t.Fatalf("verify deep frame: %v", err)
	}
	decoded, err := sbe.DecodeNode(frame, schema)
	if err != nil {
		t.Fatalf("decode deep frame: %v", err)
	}
	wantEntries := 0
	for level := 1; level <= depth+1; level++ {
		wantEntries += 1 << level
	}
	if got := countDeepEntries(decoded, 0); got != wantEntries {
		t.Fatalf("total deep entries=%d want %d", got, wantEntries)
	}

	t.Run("root max uint32 count", func(t *testing.T) {
		bad := append([]byte(nil), frame...)
		template := schema.Templates[deepTemplateID]
		rootGroup := template.Groups[0]
		countOffset := sbe.HeaderSize + rootGroup.HeaderOffset + 2
		binary.LittleEndian.PutUint32(bad[countOffset:], math.MaxUint32)
		_, err := sbe.VerifyFrame(bad, schema)
		if !errors.Is(err, sbe.ErrDimension) {
			t.Fatalf("err=%v want ErrDimension", err)
		}
	})

	t.Run("deep forged count", func(t *testing.T) {
		bad := append([]byte(nil), frame...)
		offset := deepDimensionCountOffset(schema, depth, 3)
		binary.LittleEndian.PutUint32(bad[offset:], math.MaxUint32)
		_, err := sbe.VerifyFrame(bad, schema)
		if !errors.Is(err, sbe.ErrDimension) {
			t.Fatalf("deep mutation err=%v want ErrDimension", err)
		}
		streamDecoder := sbe.NewStreamDecoder(bytes.NewReader(bad), schema)
		_, err = streamDecoder.VerifyNext()
		if !errors.Is(err, sbe.ErrDimension) && !errors.Is(err, sbe.ErrTruncated) &&
			!errors.Is(err, sbe.ErrBlockLength) && !errors.Is(err, sbe.ErrOverflow) {
			t.Fatalf("stream deep mutation err=%v", err)
		}
	})
}

const deepTemplateID uint16 = 77

func buildDeepSchema(t *testing.T, depth int) *sbe.Schema {
	t.Helper()
	schema := sbe.NewSchema(7, 1)
	var buildGroup func(level int) *sbe.Group
	buildGroup = func(level int) *sbe.Group {
		name := fmt.Sprintf("G%d", level)
		id := uint16(100 + level)
		if level == depth {
			return sbe.NewGroup(name, id, sbe.Width32,
				[]sbe.Field{sbe.FieldDef("Value", uint16(300+level), sbe.U32())}, nil, nil)
		}
		child := buildGroup(level + 1)
		return sbe.NewGroup(name, id, sbe.Width32,
			[]sbe.Field{sbe.FieldDef("Anchor", uint16(300+level), sbe.U64())},
			[]*sbe.Group{child},
			[]sbe.VarData{sbe.VarDataDef("Tail", uint16(500+level), sbe.Width32)},
		)
	}
	rootGroup := buildGroup(0)
	template := sbe.NewTemplate(deepTemplateID, "DeepNested",
		[]sbe.Field{sbe.FieldDef("RootValue", 1, sbe.U32())},
		[]*sbe.Group{rootGroup},
		[]sbe.VarData{sbe.VarDataDef("RootTail", 2, sbe.Width8)},
	)
	if err := schema.Add(template); err != nil {
		t.Fatalf("add deep schema: %v", err)
	}
	return schema
}

func buildDeepNode(depth int) *sbe.Node {
	root := sbe.NewNode()
	root.Values["RootValue"] = sbe.NodeU(1)
	root.Data["RootTail"] = []byte("R")
	root.Groups["G0"] = buildDeepEntries(0, depth, 2)
	return root
}

func buildDeepEntries(level, depth, count int) []*sbe.Node {
	entries := make([]*sbe.Node, 0, count)
	for i := 0; i < count; i++ {
		entry := sbe.NewNode()
		if level == depth {
			entry.Values["Value"] = sbe.NodeU(uint64(level*10 + i))
		} else {
			entry.Values["Anchor"] = sbe.NodeU(uint64(level*100 + i))
			entry.Groups[fmt.Sprintf("G%d", level+1)] = buildDeepEntries(level+1, depth, 2)
			entry.Data["Tail"] = []byte{byte('a' + level)}
		}
		entries = append(entries, entry)
	}
	return entries
}

func countDeepEntries(node *sbe.Node, level int) int {
	if level > 10 {
		return 0
	}
	var total int
	for _, entry := range node.Groups[fmt.Sprintf("G%d", level)] {
		total++
		total += countDeepEntries(entry, level+1)
	}
	return total
}

func deepDimensionCountOffset(schema *sbe.Schema, depth, targetLevel int) int {
	template := schema.Templates[deepTemplateID]
	rootGroup := template.Groups[0]
	if targetLevel == 0 {
		return sbe.HeaderSize + rootGroup.HeaderOffset + 2
	}
	chain := []*sbe.Group{rootGroup}
	current := rootGroup
	for level := 1; level <= targetLevel; level++ {
		current = current.Groups[0]
		chain = append(chain, current)
	}
	parentEntryStart := sbe.HeaderSize + template.RootBlockLength
	for level := 0; level < targetLevel-1; level++ {
		parentEntryStart += chain[level].BlockLength
	}
	return parentEntryStart + chain[targetLevel].HeaderOffset + 2
}

func TestSchemaLayoutContractValidation(t *testing.T) {
	t.Run("overlap rejected", func(t *testing.T) {
		schema := sbe.NewSchema(1, 1)
		template := sbe.NewTemplate(1, "Overlap",
			[]sbe.Field{
				sbe.FieldAt("A", 1, sbe.U32(), 0),
				sbe.FieldAt("B", 2, sbe.U32(), 2),
			}, nil, nil)
		if err := schema.Add(template); !errors.Is(err, sbe.ErrSchema) {
			t.Fatalf("Add overlap error=%v want ErrSchema", err)
		}
	})
	t.Run("block exceeds uint16", func(t *testing.T) {
		schema := sbe.NewSchema(1, 1)
		template := sbe.NewTemplate(1, "Huge",
			[]sbe.Field{sbe.FieldDef("Big", 1, sbe.Raw(70000))}, nil, nil)
		if err := schema.Add(template); !errors.Is(err, sbe.ErrOverflow) {
			t.Fatalf("Add huge block error=%v want ErrOverflow", err)
		}
	})
	t.Run("duplicate template rejected", func(t *testing.T) {
		schema := sbe.NewSchema(1, 1)
		if err := schema.Add(sbe.NewTemplate(1, "A", nil, nil, nil)); err != nil {
			t.Fatal(err)
		}
		err := schema.Add(sbe.NewTemplate(1, "B", nil, nil, nil))
		if !errors.Is(err, sbe.ErrSchema) {
			t.Fatalf("duplicate error=%v want ErrSchema", err)
		}
	})
}
