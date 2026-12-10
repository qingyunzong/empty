package openvpn

import (
	"bytes"
	"errors"
	"io"
	"reflect"
	"strconv"
	"testing"
)

type chunkReader struct {
	data      []byte
	chunkSize int
	position  int
}

func (r *chunkReader) Read(destination []byte) (int, error) {
	if r.position >= len(r.data) {
		return 0, io.EOF
	}

	count := r.chunkSize
	if count > len(destination) {
		count = len(destination)
	}
	if remaining := len(r.data) - r.position; count > remaining {
		count = remaining
	}

	copy(destination[:count], r.data[r.position:r.position+count])
	r.position += count
	return count, nil
}

func decodeAllForTest(t *testing.T, reader io.Reader) []*Frame {
	t.Helper()
	frames, err := DecodeAll(reader)
	if err != nil {
		t.Fatalf("DecodeAll: %v", err)
	}
	return frames
}

func TestByteAndChunkSplitEquivalence(t *testing.T) {
	stream := concatenatedSampleStream(t)
	expected := decodeAllForTest(t, bytes.NewReader(stream))

	chunkSizes := []int{1, 2, 3, 4, 7, 8, 13, 64, 4096}
	for _, chunkSize := range chunkSizes {
		t.Run("reader-chunk-"+strconv.Itoa(chunkSize), func(t *testing.T) {
			got := decodeAllForTest(t, &chunkReader{data: stream, chunkSize: chunkSize})
			if !reflect.DeepEqual(got, expected) {
				t.Fatalf("chunk size %d produced different frames", chunkSize)
			}
		})
	}

	parser := NewStreamParser()
	var byteByByte []*Frame
	for index := 0; index < len(stream); index++ {
		chunk := stream[index : index+1]
		err := parser.Feed(chunk, func(frame *Frame) error {
			byteByByte = append(byteByByte, frame)
			return nil
		})
		if err != nil {
			t.Fatalf("Feed byte %d: %v", index, err)
		}
	}
	if parser.Buffered() != 0 {
		t.Fatalf("parser buffered %d bytes after complete stream", parser.Buffered())
	}
	if !reflect.DeepEqual(byteByByte, expected) {
		t.Fatal("byte-by-byte Feed produced different frames")
	}

	var chunks [][]byte
	for index := 0; index < len(stream); index += 3 {
		end := index + 3
		if end > len(stream) {
			end = len(stream)
		}
		chunks = append(chunks, stream[index:end])
	}
	chunked, err := DecodeChunks(chunks)
	if err != nil {
		t.Fatalf("DecodeChunks: %v", err)
	}
	if !reflect.DeepEqual(chunked, expected) {
		t.Fatal("three-byte chunks produced different frames")
	}
}

func TestDecodeEmptyStream(t *testing.T) {
	frames := decodeAllForTest(t, bytes.NewReader(nil))
	if len(frames) != 0 {
		t.Fatalf("empty stream returned %d frames", len(frames))
	}

	parser := NewStreamParser()
	if err := parser.Feed(nil, func(*Frame) error {
		t.Fatal("unexpected frame from empty chunk")
		return nil
	}); err != nil {
		t.Fatal(err)
	}
}

func TestDecoderDecodeIntoReuse(t *testing.T) {
	stream := concatenatedSampleStream(t)
	expected := decodeAllForTest(t, bytes.NewReader(stream))
	decoder := NewDecoder(bytes.NewReader(stream))
	reusable := &Frame{}

	for index, want := range expected {
		if err := decoder.DecodeInto(reusable); err != nil {
			t.Fatalf("DecodeInto frame %d: %v", index, err)
		}
		if len(reusable.AckIDs) == 0 {
			reusable.AckIDs = nil
		}
		if !reflect.DeepEqual(reusable, want) {
			t.Fatalf("reused frame %d differs:\ngot:  %#v\nwant: %#v", index, reusable, want)
		}
	}

	if err := decoder.DecodeInto(reusable); !errors.Is(err, io.EOF) {
		t.Fatalf("final DecodeInto error = %v, want io.EOF", err)
	}
}
