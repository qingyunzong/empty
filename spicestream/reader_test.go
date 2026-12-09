package spicestream_test

import (
	"bytes"
	"errors"
	"fmt"
	"io"
	"reflect"
	"testing"

	"prescreen.local/ps-cc6a3daa3c/spicestream"
)

func TestMiniStreamEquivalentAcrossByteChunks(t *testing.T) {
	stream := buildMiniStream(256, 48)
	options := []spicestream.Option{
		spicestream.WithFormat(spicestream.FormatMini),
		spicestream.WithChannel(spicestream.ChannelDisplay, spicestream.DirectionServerToClient),
	}

	expected := readAllFrames(t, spicestream.NewReader(bytes.NewReader(stream), options...))
	if len(expected) != 256 {
		t.Fatalf("expected 256 frames, got %d", len(expected))
	}

	for _, chunk := range []int{1, 2, 3, 5, 7, 11, 13, 31, 64, 4096} {
		t.Run(fmt.Sprintf("chunk-%d", chunk), func(t *testing.T) {
			reader := spicestream.NewReader(&chunkReader{data: stream, chunk: chunk}, options...)
			got := readAllFrames(t, reader)
			if !reflect.DeepEqual(got, expected) {
				t.Fatalf("chunk size %d produced different frames", chunk)
			}
		})
	}

	for iteration := 0; iteration < 32; iteration++ {
		reader := spicestream.NewReader(&randomChunkReader{
			data: stream,
			rng:  newDeterministicRand(iteration),
			max:  37,
		}, options...)
		got := readAllFrames(t, reader)
		if !reflect.DeepEqual(got, expected) {
			t.Fatalf("random fragmentation iteration %d produced different frames", iteration)
		}
	}
}

func TestFullSubListFrameEquivalentAcrossByteChunks(t *testing.T) {
	frameData, _ := validSubListFrame(t)
	simple := &spicestream.Frame{
		Header: spicestream.Header{
			Format: spicestream.FormatFull,
			Serial: 7,
			Type:   spicestream.MessageCommonPing,
			Size:   4,
		},
		Body: []byte{1, 2, 3, 4},
	}
	var stream bytes.Buffer
	if _, err := stream.Write(frameData); err != nil {
		t.Fatal(err)
	}
	if err := spicestream.NewWriter(&stream).WriteFrame(simple); err != nil {
		t.Fatal(err)
	}

	options := []spicestream.Option{
		spicestream.WithFormat(spicestream.FormatFull),
		spicestream.WithChannel(spicestream.ChannelMain, spicestream.DirectionServerToClient),
	}
	expected := readAllFrames(t, spicestream.NewReader(bytes.NewReader(stream.Bytes()), options...))
	if len(expected) != 2 {
		t.Fatalf("expected 2 frames, got %d", len(expected))
	}

	first := expected[0]
	if first.Serial != 42 || first.Type != 103 || first.SubListOffset != 9 {
		t.Fatalf("unexpected full header: %+v", first.Header)
	}
	if string(first.MainBody()) != "main-body" {
		t.Fatalf("main body = %q", first.MainBody())
	}
	if first.SubList == nil || first.SubList.Count != 2 || !reflect.DeepEqual(first.SubList.Offsets, []uint32{19, 28}) {
		t.Fatalf("unexpected sub-list: %+v", first.SubList)
	}
	firstSub, err := first.SubList.Message(first.Body, 0)
	if err != nil {
		t.Fatal(err)
	}
	if firstSub.Type != spicestream.MessageCommonPing || string(firstSub.Body) != "abc" {
		t.Fatalf("unexpected first sub-message: %+v", firstSub)
	}
	secondSub, err := first.SubList.Message(first.Body, 1)
	if err != nil {
		t.Fatal(err)
	}
	if secondSub.Type != 103 || string(secondSub.Body) != "xy" {
		t.Fatalf("unexpected second sub-message: %+v", secondSub)
	}

	for _, chunk := range []int{1, 2, 4, 6, 9, 10, 17, 23, 100} {
		reader := spicestream.NewReader(&chunkReader{data: stream.Bytes(), chunk: chunk}, options...)
		got := readAllFrames(t, reader)
		if !reflect.DeepEqual(got, expected) {
			t.Fatalf("chunk size %d produced different full/sub-list frames", chunk)
		}
	}
}

func TestOversizedDeclaredSizeRejected(t *testing.T) {
	header := appendMiniHeaderRaw(spicestream.MessageFirstChannelSpecific, spicestream.DefaultMaxBodySize+1)
	reader := spicestream.NewMiniReader(bytes.NewReader(header),
		spicestream.WithChannel(spicestream.ChannelDisplay, spicestream.DirectionServerToClient))
	_, err := reader.ReadFrame()
	if !errors.Is(err, spicestream.ErrFrameTooLarge) {
		t.Fatalf("expected ErrFrameTooLarge, got %v", err)
	}
}

func TestConfiguredBodyLimitBoundary(t *testing.T) {
	payload := bytes.Repeat([]byte("q"), 1024)
	data := encodeMiniFrame(t, spicestream.MessageFirstChannelSpecific, payload)
	reader := spicestream.NewMiniReader(bytes.NewReader(data),
		spicestream.WithMaxBodySize(1024),
		spicestream.WithChannel(spicestream.ChannelDisplay, spicestream.DirectionServerToClient))
	frame, err := reader.ReadFrame()
	if err != nil {
		t.Fatalf("1024-byte body should be allowed: %v", err)
	}
	if len(frame.Body) != 1024 {
		t.Fatalf("body length = %d", len(frame.Body))
	}

	tooLarge := encodeMiniFrame(t, spicestream.MessageFirstChannelSpecific, bytes.Repeat([]byte("q"), 1025))
	reader = spicestream.NewMiniReader(bytes.NewReader(tooLarge),
		spicestream.WithMaxBodySize(1024),
		spicestream.WithChannel(spicestream.ChannelDisplay, spicestream.DirectionServerToClient))
	_, err = reader.ReadFrame()
	if !errors.Is(err, spicestream.ErrFrameTooLarge) {
		t.Fatalf("expected configured limit error, got %v", err)
	}

	if got := spicestream.DefaultMaxBodySize; got != 16<<20 {
		t.Fatalf("default cap = %d", got)
	}
}

func TestChannelMessageMismatch(t *testing.T) {
	mismatch := &spicestream.Frame{
		Header: spicestream.Header{
			Format: spicestream.FormatFull,
			Serial: 1,
			Type:   spicestream.MessageDisplayDrawFill,
			Size:   1,
		},
		Body: []byte{0},
	}
	data, err := spicestream.EncodeFrame(*mismatch)
	if err != nil {
		t.Fatal(err)
	}

	reader := spicestream.NewFullReader(bytes.NewReader(data),
		spicestream.WithChannel(spicestream.ChannelMain, spicestream.DirectionServerToClient))
	_, err = reader.ReadFrame()
	if !errors.Is(err, spicestream.ErrMessageMismatch) {
		t.Fatalf("expected channel mismatch, got %v", err)
	}

	unknownChannel := spicestream.NewMiniReader(bytes.NewReader(
		appendMiniHeaderRaw(spicestream.MessageFirstChannelSpecific, 0)),
		spicestream.WithChannel(spicestream.ChannelType(99), spicestream.DirectionServerToClient))
	_, err = unknownChannel.ReadFrame()
	if !errors.Is(err, spicestream.ErrMessageMismatch) {
		t.Fatalf("expected unknown channel error, got %v", err)
	}

	displayReader := spicestream.NewFullReader(bytes.NewReader(data),
		spicestream.WithChannel(spicestream.ChannelDisplay, spicestream.DirectionServerToClient))
	if _, err := displayReader.ReadFrame(); err != nil {
		t.Fatalf("display draw code should be accepted on display channel: %v", err)
	}

	customErr := errors.New("custom policy reject")
	customReader := spicestream.NewMiniReader(bytes.NewReader(
		appendMiniHeaderRaw(spicestream.MessageFirstChannelSpecific, 0)),
		spicestream.WithMessageValidator(spicestream.MessageValidatorFunc(
			func(spicestream.ChannelType, spicestream.Direction, uint16) error { return customErr })))
	_, err = customReader.ReadFrame()
	if !errors.Is(err, customErr) {
		t.Fatalf("custom validator error not propagated: %v", err)
	}
}

func TestTruncatedAndEmptyStreams(t *testing.T) {
	reader := spicestream.NewMiniReader(bytes.NewReader(nil))
	if _, err := reader.ReadFrame(); !errors.Is(err, io.EOF) {
		t.Fatalf("empty stream should return io.EOF, got %v", err)
	}

	partialHeader := []byte{1, 2}
	reader = spicestream.NewMiniReader(bytes.NewReader(partialHeader))
	if _, err := reader.ReadFrame(); !errors.Is(err, spicestream.ErrShortHeader) {
		t.Fatalf("expected ErrShortHeader, got %v", err)
	}

	validHeader := appendMiniHeaderRaw(101, 10)
	truncatedBody := append(validHeader, []byte{1, 2, 3}...)
	reader = spicestream.NewMiniReader(bytes.NewReader(truncatedBody))
	if _, err := reader.ReadFrame(); !errors.Is(err, spicestream.ErrShortBody) {
		t.Fatalf("expected ErrShortBody, got %v", err)
	}
}

func appendMiniHeaderRaw(messageType uint16, size uint32) []byte {
	return spicestream.AppendMiniHeader(nil, messageType, size)
}
