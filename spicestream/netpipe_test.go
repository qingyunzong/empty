package spicestream_test

import (
	"bytes"
	"net"
	"testing"

	"prescreen.local/ps-cc6a3daa3c/spicestream"
)

func TestNetPipeArbitraryWrites(t *testing.T) {
	stream := buildMiniStream(128, 24)
	expected := readAllFrames(t, spicestream.NewMiniReader(bytes.NewReader(stream),
		spicestream.WithChannel(spicestream.ChannelDisplay, spicestream.DirectionServerToClient)))

	server, client := net.Pipe()
	defer server.Close()
	defer client.Close()

	go func() {
		defer server.Close()
		for offset := 0; offset < len(stream); {
			chunkSize := 1 + (offset*7)%19
			if remaining := len(stream) - offset; chunkSize > remaining {
				chunkSize = remaining
			}
			if _, err := server.Write(stream[offset : offset+chunkSize]); err != nil {
				return
			}
			offset += chunkSize
		}
	}()

	reader := spicestream.NewMiniReader(client,
		spicestream.WithChannel(spicestream.ChannelDisplay, spicestream.DirectionServerToClient))
	got := readAllFrames(t, reader)
	if len(got) != len(expected) {
		t.Fatalf("received %d frames, want %d", len(got), len(expected))
	}
	for i := range expected {
		if got[i].Type != expected[i].Type || !bytes.Equal(got[i].Body, expected[i].Body) {
			t.Fatalf("frame %d mismatch", i)
		}
	}
}
