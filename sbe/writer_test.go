package sbe_test

import (
	"bytes"
	"testing"

	"prescreen.local/ps-877bc5ccb7/sbe"
)

func TestStreamWriterRoundTrip(t *testing.T) {
	snapshot := sampleMarketSnapshot()
	var output bytes.Buffer
	writer := sbe.NewStreamWriter(&output)
	if err := writer.WriteMarket(snapshot); err != nil {
		t.Fatal(err)
	}
	if err := writer.WriteMarket(snapshot); err != nil {
		t.Fatal(err)
	}

	frames, err := sbe.MarketSchema.Split(output.Bytes())
	if err != nil {
		t.Fatal(err)
	}
	if len(frames) != 2 {
		t.Fatalf("frames=%d", len(frames))
	}
	for i, frame := range frames {
		decoded, err := sbe.DecodeMarket(frame.Bytes)
		if err != nil {
			t.Fatalf("frame %d decode: %v", i, err)
		}
		if decoded.Sequence != snapshot.Sequence || decoded.BookCount != snapshot.BookCount {
			t.Fatalf("frame %d mismatch: %+v", i, decoded)
		}
	}

	node, err := sbe.DecodeNode(frames[0].Bytes, sbe.MarketSchema)
	if err != nil {
		t.Fatal(err)
	}
	var nodeOutput bytes.Buffer
	nodeWriter := sbe.NewStreamWriter(&nodeOutput)
	if err := nodeWriter.WriteNode(sbe.MarketSchema, sbe.MarketTemplateID, node); err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(nodeOutput.Bytes(), frames[0].Bytes) {
		t.Fatal("StreamWriter.WriteNode did not reproduce frame")
	}
}
