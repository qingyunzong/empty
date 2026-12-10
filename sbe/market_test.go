package sbe_test

import (
	"bytes"
	"errors"
	"io"
	"math/rand"
	"testing"

	"prescreen.local/ps-877bc5ccb7/sbe"
)

func sampleMarketSnapshot() *sbe.MarketSnapshot {
	snapshot := &sbe.MarketSnapshot{
		Sequence:    0x123456789ABCDEF0,
		TimestampNs: 1733800000123456789,
		SymbolID:    4242,
		State:       2,
		Flags:       0xA5,
		Reserved:    0x0F00,
		Symbol:      []byte("AAPL"),
		BookCount:   2,
	}
	snapshot.Books[0] = sbe.MarketBook{
		ID:         101,
		LastPrice:  10050,
		LastSize:   1000,
		Flags:      1,
		Name:       []byte("BID"),
		LevelCount: 2,
		Levels: [sbe.MarketMaxLevels]sbe.QuoteLevel{
			{Price: 10000, Size: 100},
			{Price: 9999, Size: 200},
		},
	}
	snapshot.Books[1] = sbe.MarketBook{
		ID:         102,
		LastPrice:  10060,
		LastSize:   800,
		Flags:      2,
		Name:       []byte("ASK"),
		LevelCount: 3,
		Levels: [sbe.MarketMaxLevels]sbe.QuoteLevel{
			{Price: 10060, Size: 150},
			{Price: 10061, Size: 250},
			{Price: 10062, Size: 350},
		},
	}
	return snapshot
}

func mustEncodeMarket(t testing.TB, snapshot *sbe.MarketSnapshot) []byte {
	t.Helper()
	frame, err := sbe.AppendMarket(nil, snapshot)
	if err != nil {
		t.Fatalf("AppendMarket: %v", err)
	}
	return frame
}

func TestMarketRoundTripAndSchemaVerification(t *testing.T) {
	snapshot := sampleMarketSnapshot()
	frame := mustEncodeMarket(t, snapshot)

	span, err := sbe.VerifyExact(frame, sbe.MarketSchema)
	if err != nil {
		t.Fatalf("VerifyExact: %v", err)
	}
	if span.End != len(frame) {
		t.Fatalf("span end=%d frame=%d", span.End, len(frame))
	}

	decoded, err := sbe.DecodeMarket(frame)
	if err != nil {
		t.Fatalf("DecodeMarket: %v", err)
	}
	if decoded.Sequence != snapshot.Sequence || decoded.TimestampNs != snapshot.TimestampNs ||
		decoded.SymbolID != snapshot.SymbolID || decoded.State != snapshot.State ||
		decoded.Flags != snapshot.Flags || decoded.Reserved != snapshot.Reserved {
		t.Fatalf("root fields mismatch: %+v", decoded)
	}
	if string(decoded.Symbol) != "AAPL" {
		t.Fatalf("symbol=%q", decoded.Symbol)
	}
	if decoded.BookCount != 2 {
		t.Fatalf("BookCount=%d", decoded.BookCount)
	}
	for bookIndex, expected := range snapshot.Books[:2] {
		actual := decoded.Books[bookIndex]
		if actual.ID != expected.ID || actual.LastPrice != expected.LastPrice ||
			actual.LastSize != expected.LastSize || actual.Flags != expected.Flags ||
			string(actual.Name) != string(expected.Name) || actual.LevelCount != expected.LevelCount {
			t.Fatalf("book %d mismatch: actual=%+v expected=%+v", bookIndex, actual, expected)
		}
		for levelIndex := 0; levelIndex < expected.LevelCount; levelIndex++ {
			if actual.Levels[levelIndex] != expected.Levels[levelIndex] {
				t.Fatalf("book %d level %d mismatch: %+v", bookIndex, levelIndex, actual.Levels[levelIndex])
			}
		}
	}
}

func TestGenericNodeDecodeAndDeterministicReencode(t *testing.T) {
	frame := mustEncodeMarket(t, sampleMarketSnapshot())
	node, err := sbe.DecodeNode(frame, sbe.MarketSchema)
	if err != nil {
		t.Fatalf("DecodeNode: %v", err)
	}
	if got := node.Values["Sequence"].U; got != sampleMarketSnapshot().Sequence {
		t.Fatalf("Sequence node=%d", got)
	}
	if string(node.Data["Symbol"]) != "AAPL" {
		t.Fatalf("Symbol node=%q", node.Data["Symbol"])
	}
	books := node.Groups["Books"]
	if len(books) != 2 {
		t.Fatalf("node books=%d", len(books))
	}
	if got := books[0].Values["BookID"].U; got != 101 {
		t.Fatalf("BookID=%d", got)
	}
	levels := books[0].Groups["Levels"]
	if len(levels) != 2 || levels[1].Values["Price"].I != 9999 || levels[1].Values["Size"].U != 200 {
		t.Fatalf("nested levels mismatch: %+v", levels)
	}
	if string(books[1].Data["BookName"]) != "ASK" {
		t.Fatalf("book name=%q", books[1].Data["BookName"])
	}

	reencoded, err := sbe.AppendNode(nil, sbe.MarketSchema, sbe.MarketTemplateID, node)
	if err != nil {
		t.Fatalf("AppendNode: %v", err)
	}
	if !bytes.Equal(reencoded, frame) {
		t.Fatalf("generic re-encode is not byte-identical\nfirst diff at %d", firstDiff(reencoded, frame))
	}
}

func TestSchemaSplitConcatenatedFrames(t *testing.T) {
	first := sampleMarketSnapshot()
	second := sampleMarketSnapshot()
	second.Sequence = 1
	second.Symbol = []byte("GOOG")
	second.Books[0].LevelCount = 1
	second.Books[0].Levels[1] = sbe.QuoteLevel{}
	second.Books[1].LevelCount = 0
	second.Books[1].Name = []byte("")

	frameOne := mustEncodeMarket(t, first)
	frameTwo := mustEncodeMarket(t, second)
	stream := append(append([]byte{}, frameOne...), frameTwo...)

	frames, err := sbe.MarketSchema.Split(stream)
	if err != nil {
		t.Fatalf("Split: %v", err)
	}
	if len(frames) != 2 {
		t.Fatalf("frames=%d", len(frames))
	}
	if frames[0].Start != 0 || frames[0].End != len(frameOne) || !bytes.Equal(frames[0].Bytes, frameOne) {
		t.Fatalf("first span wrong: %+v", frames[0])
	}
	if frames[1].Start != len(frameOne) || frames[1].End != len(stream) || !bytes.Equal(frames[1].Bytes, frameTwo) {
		t.Fatalf("second span wrong: %+v", frames[1])
	}
	if !bytes.Equal(joinFrameBytes(frames), stream) {
		t.Fatal("frame slices do not reconstruct input exactly")
	}

	decodedSecond, err := sbe.DecodeMarket(frames[1].Bytes)
	if err != nil {
		t.Fatalf("decode second split frame: %v", err)
	}
	if decodedSecond.Sequence != 1 || string(decodedSecond.Symbol) != "GOOG" ||
		decodedSecond.Books[1].LevelCount != 0 || string(decodedSecond.Books[1].Name) != "" {
		t.Fatalf("second decoded mismatch: %+v", decodedSecond)
	}
}

type chunkReader struct {
	data []byte
	pos  int
	size int
}

func (r *chunkReader) Read(p []byte) (int, error) {
	if r.pos >= len(r.data) {
		return 0, io.EOF
	}
	remaining := len(r.data) - r.pos
	n := r.size
	if n > len(p) {
		n = len(p)
	}
	if n > remaining {
		n = remaining
	}
	if n <= 0 {
		return 0, io.ErrShortBuffer
	}
	copy(p[:n], r.data[r.pos:r.pos+n])
	r.pos += n
	return n, nil
}

func TestStreamChunkingIsEquivalent(t *testing.T) {
	snapshots := []*sbe.MarketSnapshot{sampleMarketSnapshot(), sampleMarketSnapshot(), sampleMarketSnapshot()}
	snapshots[1].Sequence = 2
	snapshots[2].Sequence = 3
	stream := []byte{}
	expectedLengths := make([]int64, len(snapshots))
	for i, snapshot := range snapshots {
		frame := mustEncodeMarket(t, snapshot)
		expectedLengths[i] = int64(len(frame))
		stream = append(stream, frame...)
	}

	splitFrames, err := sbe.MarketSchema.Split(stream)
	if err != nil {
		t.Fatalf("Split baseline: %v", err)
	}
	if len(splitFrames) != len(snapshots) {
		t.Fatalf("split count=%d", len(splitFrames))
	}
	for i, frame := range splitFrames {
		if int64(len(frame.Bytes)) != expectedLengths[i] {
			t.Fatalf("split length %d: got %d want %d", i, len(frame.Bytes), expectedLengths[i])
		}
	}

	for chunkSize := 1; chunkSize <= 64; chunkSize++ {
		reader := &chunkReader{data: stream, size: chunkSize}
		decoder := sbe.NewStreamDecoder(reader, sbe.MarketSchema)
		for frameIndex, expected := range expectedLengths {
			info, err := decoder.VerifyNext()
			if err != nil {
				t.Fatalf("chunkSize=%d frame=%d VerifyNext: %v", chunkSize, frameIndex, err)
			}
			if info.FrameBytes != expected {
				t.Fatalf("chunkSize=%d frame=%d length=%d want %d", chunkSize, frameIndex, info.FrameBytes, expected)
			}
			if info.Header.TemplateID != sbe.MarketTemplateID {
				t.Fatalf("chunkSize=%d template=%d", chunkSize, info.Header.TemplateID)
			}
		}
		if _, err := decoder.VerifyNext(); !errors.Is(err, io.EOF) {
			t.Fatalf("chunkSize=%d final error=%v want io.EOF", chunkSize, err)
		}
		if reader.pos != len(stream) {
			t.Fatalf("chunkSize=%d consumed=%d total=%d", chunkSize, reader.pos, len(stream))
		}
	}

	rng := rand.New(rand.NewSource(0x877bc5ccb7))
	for trial := 0; trial < 200; trial++ {
		reader := &randomChunkReader{data: stream, rng: rng}
		count, err := sbe.VerifyStream(reader, sbe.MarketSchema)
		if err != nil {
			t.Fatalf("random chunks trial %d: %v", trial, err)
		}
		if count != len(snapshots) || reader.pos != len(stream) {
			t.Fatalf("random chunks trial %d count=%d pos=%d", trial, count, reader.pos)
		}
	}
}

type randomChunkReader struct {
	data []byte
	pos  int
	rng  *rand.Rand
}

func (r *randomChunkReader) Read(p []byte) (int, error) {
	if r.pos >= len(r.data) {
		return 0, io.EOF
	}
	maxChunk := r.rng.Intn(17) + 1
	n := maxChunk
	if n > len(p) {
		n = len(p)
	}
	if remaining := len(r.data) - r.pos; n > remaining {
		n = remaining
	}
	copy(p[:n], r.data[r.pos:r.pos+n])
	r.pos += n
	return n, nil
}

func firstDiff(a, b []byte) int {
	limit := len(a)
	if len(b) < limit {
		limit = len(b)
	}
	for i := 0; i < limit; i++ {
		if a[i] != b[i] {
			return i
		}
	}
	return limit
}

func joinFrameBytes(frames []sbe.Frame) []byte {
	var joined []byte
	for _, frame := range frames {
		joined = append(joined, frame.Bytes...)
	}
	return joined
}
