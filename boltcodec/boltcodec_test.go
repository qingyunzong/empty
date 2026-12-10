package boltcodec

import (
	"bytes"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"math"
	"math/rand"
	"sync"
	"testing"
)

func sampleFrames() []*Frame {
	return []*Frame{
		{
			Version:     ProtocolV1,
			Type:        TypeRequest,
			CommandCode: CommandRPCRequest,
			RequestID:   1001,
			Timeout:     3000,
			ClassName:   []byte("com.example.AccountService"),
			Header:      []byte(`{"trace":"1"}`),
			Content:     []byte("request body"),
		},
		{
			Version:        ProtocolV1,
			Type:           TypeResponse,
			CommandCode:    CommandRPCResponse,
			RequestID:      1001,
			ResponseStatus: 0,
			Header:         []byte(`{"trace":"1"}`),
			Content:        []byte("response body"),
		},
		{
			Version:        ProtocolV2,
			Type:           TypeRequest,
			CommandCode:    CommandRPCRequest,
			RequestID:      2002,
			Timeout:        5000,
			HasCRC:         true,
			ClassName:      []byte("com.example.OrderService"),
			Header:         []byte("v2-header"),
			Content:        []byte("v2 request body"),
			ProtocolSwitch: 0x20,
		},
		{
			Version:        ProtocolV2,
			Type:           TypeResponse,
			CommandCode:    CommandRPCResponse,
			RequestID:      2002,
			ResponseStatus: 200,
			HasCRC:         true,
			Header:         []byte("v2-response-header"),
			Content:        []byte("v2 response body"),
			ProtocolSwitch: 0x40,
		},
	}
}

func TestRoundTripAllFrameShapes(t *testing.T) {
	for _, frame := range sampleFrames() {
		encoded, err := MarshalFrame(frame)
		if err != nil {
			t.Fatalf("MarshalFrame(%d/%d): %v", frame.Version, frame.Type, err)
		}
		decoder, err := NewDecoder()
		if err != nil {
			t.Fatal(err)
		}
		if _, err := decoder.Write(encoded); err != nil {
			t.Fatal(err)
		}
		got, err := decoder.Next()
		if err != nil {
			t.Fatalf("Next(%d/%d): %v", frame.Version, frame.Type, err)
		}
		assertFrameEqual(t, frame, got)
		if got.HasCRC && got.CRC32 == 0 {
			t.Fatal("expected decoded CRC value to be retained")
		}
	}
}

func TestArbitraryFragmentationIsEquivalent(t *testing.T) {
	stream := marshalAll(t, sampleFrames())
	reference := decodeAll(t, stream)
	for split := 1; split < len(stream); split++ {
		t.Run(fmt.Sprintf("split_%d", split), func(t *testing.T) {
			decoder, err := NewDecoder()
			if err != nil {
				t.Fatal(err)
			}
			if _, err := decoder.Write(stream[:split]); err != nil {
				t.Fatal(err)
			}
			frame, err := decoder.Next()
			if err != nil {
				t.Fatal(err)
			}
			if _, err := decoder.Write(stream[split:]); err != nil {
				t.Fatal(err)
			}
			if frame != nil {
				assertFrameEqual(t, reference[0], frame.Clone())
				got := drainDecoder(t, decoder)
				assertFramesEqual(t, reference[1:], got)
				return
			}
			assertFramesEqual(t, reference, drainDecoder(t, decoder))
		})
	}
}

func TestOneByteFragments(t *testing.T) {
	stream := marshalAll(t, sampleFrames())
	decoder, err := NewDecoder()
	if err != nil {
		t.Fatal(err)
	}
	for index, value := range stream {
		if _, err := decoder.Write([]byte{value}); err != nil {
			t.Fatalf("write byte %d: %v", index, err)
		}
	}
	assertFramesEqual(t, decodeAll(t, stream), drainDecoder(t, decoder))
}

func TestRandomFragmentationIsEquivalent(t *testing.T) {
	stream := marshalAll(t, sampleFrames())
	reference := decodeAll(t, stream)
	random := rand.New(rand.NewSource(1))

	for iteration := 0; iteration < 100; iteration++ {
		decoder, err := NewDecoder()
		if err != nil {
			t.Fatal(err)
		}
		position := 0
		for position < len(stream) {
			step := random.Intn(17) + 1
			end := position + step
			if end > len(stream) {
				end = len(stream)
			}
			if _, err := decoder.Write(stream[position:end]); err != nil {
				t.Fatal(err)
			}
			position = end
		}
		assertFramesEqual(t, reference, drainDecoder(t, decoder))
	}
}

func TestMultiFrameWriteAndCompaction(t *testing.T) {
	stream := marshalAll(t, sampleFrames())
	decoder, err := NewDecoder()
	if err != nil {
		t.Fatal(err)
	}
	if _, err := decoder.Write(stream[:3]); err != nil {
		t.Fatal(err)
	}
	if _, err := decoder.Write(stream[3:25]); err != nil {
		t.Fatal(err)
	}
	if first, err := decoder.Next(); err != nil || first != nil {
		t.Fatalf("partial first frame = %v, %v", first, err)
	}
	if _, err := decoder.Write(stream[25:]); err != nil {
		t.Fatal(err)
	}
	assertFramesEqual(t, sampleFrames(), drainDecoder(t, decoder))
}

func TestCRC32TruncatedAndTampered(t *testing.T) {
	frame := &Frame{
		Version:     ProtocolV2,
		Type:        TypeRequest,
		CommandCode: CommandRPCRequest,
		RequestID:   7,
		Timeout:     9,
		HasCRC:      true,
		ClassName:   []byte("Service"),
		Header:      []byte("h"),
		Content:     []byte("c"),
	}
	encoded, err := MarshalFrame(frame)
	if err != nil {
		t.Fatal(err)
	}

	decoder, err := NewDecoder()
	if err != nil {
		t.Fatal(err)
	}
	if _, err := decoder.Write(encoded[:len(encoded)-1]); err != nil {
		t.Fatal(err)
	}
	if got, err := decoder.Next(); got != nil || err != nil {
		t.Fatalf("truncated CRC = %v, %v", got, err)
	}

	tampered := append([]byte(nil), encoded...)
	tampered[len(tampered)-5] ^= 0x01
	decoder, err = NewDecoder()
	if err != nil {
		t.Fatal(err)
	}
	if _, err := decoder.Write(tampered); err != nil {
		t.Fatal(err)
	}
	if _, err := decoder.Next(); !errors.Is(err, ErrChecksum) {
		t.Fatalf("tampered CRC error = %v", err)
	}
}

func TestDeclaredCRCMissingIsTruncated(t *testing.T) {
	frame := &Frame{
		Version:     ProtocolV2,
		Type:        TypeResponse,
		CommandCode: CommandRPCResponse,
		RequestID:   8,
		HasCRC:      true,
		Header:      []byte("h"),
		Content:     []byte("c"),
	}
	encoded, err := MarshalFrame(frame)
	if err != nil {
		t.Fatal(err)
	}

	decoder, err := NewDecoder()
	if err != nil {
		t.Fatal(err)
	}
	if _, err := decoder.Write(encoded[:len(encoded)-4]); err != nil {
		t.Fatal(err)
	}
	if got, err := decoder.Next(); got != nil || err != nil {
		t.Fatalf("missing CRC = %v, %v", got, err)
	}
	if err := decoder.Close(); err != nil {
		t.Fatal(err)
	}
	if _, err := decoder.Next(); !errors.Is(err, io.ErrUnexpectedEOF) {
		t.Fatalf("closed truncated stream error = %v", err)
	}
}

func TestLengthOverflowRejected(t *testing.T) {
	frame := &Frame{
		Version:     ProtocolV2,
		Type:        TypeRequest,
		CommandCode: CommandRPCRequest,
		RequestID:   9,
		Timeout:     1,
		ClassName:   []byte("Service"),
		Header:      []byte("header"),
		Content:     []byte("content"),
	}
	encoded, err := MarshalFrame(frame)
	if err != nil {
		t.Fatal(err)
	}

	t.Run("content_length_overflow", func(t *testing.T) {
		malformed := append([]byte(nil), encoded...)
		binary.BigEndian.PutUint32(malformed[18:22], math.MaxUint32)
		decoder, err := NewDecoder(WithMaxFrameSize(MaximumFrameSize))
		if err != nil {
			t.Fatal(err)
		}
		if _, err := decoder.Write(malformed); err != nil {
			t.Fatal(err)
		}
		if _, err := decoder.Next(); !errors.Is(err, ErrFrameTooLarge) {
			t.Fatalf("overflow error = %v", err)
		}
	})

	t.Run("sum_exceeds_max", func(t *testing.T) {
		malformed := append([]byte(nil), encoded...)
		binary.BigEndian.PutUint32(malformed[18:22], uint32(MaximumFrameSize))
		decoder, err := NewDecoder(WithMaxFrameSize(1024))
		if err != nil {
			t.Fatal(err)
		}
		if _, err := decoder.Write(malformed); err != nil {
			t.Fatal(err)
		}
		if _, err := decoder.Next(); !errors.Is(err, ErrFrameTooLarge) {
			t.Fatalf("oversize error = %v", err)
		}
	})
}

func TestDeclaredSegmentLengthsAreValidated(t *testing.T) {
	frame := &Frame{
		Version:     ProtocolV1,
		Type:        TypeRequest,
		CommandCode: CommandRPCRequest,
		RequestID:   11,
		Timeout:     1,
		ClassName:   []byte("Service"),
		Header:      []byte("header"),
		Content:     []byte("content"),
	}
	encoded, err := MarshalFrame(frame)
	if err != nil {
		t.Fatal(err)
	}

	t.Run("class_length", func(t *testing.T) {
		malformed := append([]byte(nil), encoded...)
		binary.BigEndian.PutUint16(malformed[12:14], 65535)
		decoder, err := NewDecoder(WithMaxFrameSize(128))
		if err != nil {
			t.Fatal(err)
		}
		if _, err := decoder.Write(malformed); err != nil {
			t.Fatal(err)
		}
		if _, err := decoder.Next(); !errors.Is(err, ErrFrameTooLarge) {
			t.Fatalf("class length error = %v", err)
		}
	})

	t.Run("header_length", func(t *testing.T) {
		malformed := append([]byte(nil), encoded...)
		binary.BigEndian.PutUint16(malformed[14:16], 65535)
		decoder, err := NewDecoder(WithMaxFrameSize(128))
		if err != nil {
			t.Fatal(err)
		}
		if _, err := decoder.Write(malformed); err != nil {
			t.Fatal(err)
		}
		if _, err := decoder.Next(); !errors.Is(err, ErrFrameTooLarge) {
			t.Fatalf("header length error = %v", err)
		}
	})
}

func TestProtocolSwitchBitsArePreserved(t *testing.T) {
	frame := &Frame{
		Version:        ProtocolV2,
		Type:           TypeRequest,
		CommandCode:    CommandRPCRequest,
		RequestID:      12,
		Timeout:        100,
		ProtocolSwitch: 0x80,
		HasCRC:         true,
		ClassName:      []byte("Service"),
		Header:         []byte("h"),
		Content:        []byte("c"),
	}
	encoded, err := MarshalFrame(frame)
	if err != nil {
		t.Fatal(err)
	}
	decoder, err := NewDecoder()
	if err != nil {
		t.Fatal(err)
	}
	if _, err := decoder.Write(encoded); err != nil {
		t.Fatal(err)
	}
	got, err := decoder.Next()
	if err != nil {
		t.Fatal(err)
	}
	if got.ProtocolSwitch != 0x81 || !got.HasCRC {
		t.Fatalf("protocol switch = %#x, has CRC = %v", got.ProtocolSwitch, got.HasCRC)
	}
}

func TestInvalidProtocolAndFrameTypes(t *testing.T) {
	encoded, err := MarshalFrame(sampleFrames()[0])
	if err != nil {
		t.Fatal(err)
	}

	malformed := append([]byte(nil), encoded...)
	malformed[1] = 3
	if _, err := decodeMalformed(malformed); !errors.Is(err, ErrInvalidProtocol) {
		t.Fatalf("version error = %v", err)
	}

	malformed = append([]byte(nil), encoded...)
	malformed[2] = 9
	if _, err := decodeMalformed(malformed); !errors.Is(err, ErrInvalidFrameType) {
		t.Fatalf("type error = %v", err)
	}

	v2Command := &Frame{Version: ProtocolV1, Type: TypeRequest, CommandCode: 300}
	if _, err := MarshalFrame(v2Command); !errors.Is(err, ErrInvalidCommandCode) {
		t.Fatalf("v1 command error = %v", err)
	}

	v1CRC := &Frame{Version: ProtocolV1, Type: TypeRequest, HasCRC: true}
	if _, err := MarshalFrame(v1CRC); !errors.Is(err, ErrCRCNotSupported) {
		t.Fatalf("v1 CRC error = %v", err)
	}

	responseClass := &Frame{Version: ProtocolV2, Type: TypeResponse, ClassName: []byte("x")}
	if _, err := MarshalFrame(responseClass); !errors.Is(err, ErrInvalidLength) {
		t.Fatalf("response class error = %v", err)
	}
}

func TestFrameReaderAndEncoder(t *testing.T) {
	var buffer bytes.Buffer
	encoder, err := NewFrameEncoder(&buffer)
	if err != nil {
		t.Fatal(err)
	}
	for _, frame := range sampleFrames() {
		if err := encoder.WriteFrame(frame); err != nil {
			t.Fatal(err)
		}
	}

	reader, err := NewFrameReader(bytes.NewReader(buffer.Bytes()))
	if err != nil {
		t.Fatal(err)
	}
	var got []*Frame
	for {
		frame, err := reader.Next()
		if errors.Is(err, io.EOF) {
			break
		}
		if err != nil {
			t.Fatal(err)
		}
		got = append(got, frame.Clone())
	}
	assertFramesEqual(t, sampleFrames(), got)
}

func TestMaximumFrameMemoryBoundary(t *testing.T) {
	const testLimit = 128
	oversize := &Frame{
		Version:     ProtocolV2,
		Type:        TypeRequest,
		CommandCode: CommandRPCRequest,
		RequestID:   10,
		Timeout:     1,
		ClassName:   []byte("x"),
		Header:      bytes.Repeat([]byte("h"), testLimit),
	}
	if _, err := MarshalFrame(oversize, WithMaxFrameSize(testLimit)); !errors.Is(err, ErrFrameTooLarge) {
		t.Fatalf("oversize encode error = %v", err)
	}

	decoder, err := NewDecoder(WithMaxFrameSize(testLimit))
	if err != nil {
		t.Fatal(err)
	}
	if _, err := decoder.Write(make([]byte, testLimit+1)); !errors.Is(err, ErrFrameTooLarge) {
		t.Fatalf("oversize write error = %v", err)
	}

	if _, err := NewDecoder(WithMaxFrameSize(MaximumFrameSize + 1)); !errors.Is(err, ErrInvalidConfiguration) {
		t.Fatalf("invalid maximum size error = %v", err)
	}
}

func TestNilFrameAndPartialHeader(t *testing.T) {
	if _, err := MarshalFrame(nil); !errors.Is(err, ErrInvalidFrame) {
		t.Fatalf("nil frame error = %v", err)
	}

	decoder, err := NewDecoder()
	if err != nil {
		t.Fatal(err)
	}
	if _, err := decoder.Write([]byte{ProtocolCodeBolt, ProtocolV2, TypeRequest}); err != nil {
		t.Fatal(err)
	}
	if frame, err := decoder.Next(); frame != nil || err != nil {
		t.Fatalf("partial header = %v, %v", frame, err)
	}
	if err := decoder.Close(); err != nil {
		t.Fatal(err)
	}
	if _, err := decoder.Next(); !errors.Is(err, io.ErrUnexpectedEOF) {
		t.Fatalf("partial header close error = %v", err)
	}
}

func TestConcurrentIndependentStreams(t *testing.T) {
	encoded := make([][]byte, len(sampleFrames()))
	for index, frame := range sampleFrames() {
		data, err := MarshalFrame(frame)
		if err != nil {
			t.Fatal(err)
		}
		encoded[index] = data
	}

	const goroutines = 64
	var wait sync.WaitGroup
	errCh := make(chan error, goroutines)
	wait.Add(goroutines)
	for worker := 0; worker < goroutines; worker++ {
		go func(worker int) {
			defer wait.Done()
			for iteration := 0; iteration < 50; iteration++ {
				decoder, err := NewDecoder()
				if err != nil {
					errCh <- err
					return
				}
				for index, data := range encoded {
					offset := (worker + iteration + index) % len(data)
					if _, err := decoder.Write(data[:offset]); err != nil {
						errCh <- err
						return
					}
					if _, err := decoder.Write(data[offset:]); err != nil {
						errCh <- err
						return
					}
					frame, err := decoder.Next()
					if err != nil {
						errCh <- err
						return
					}
					assertFrameFields(sampleFrames()[index], frame)
				}
			}
		}(worker)
	}
	wait.Wait()
	close(errCh)
	for err := range errCh {
		if err != nil {
			t.Fatal(err)
		}
	}
}

func BenchmarkDecodeSmallFrames(b *testing.B) {
	frame := &Frame{
		Version:     ProtocolV2,
		Type:        TypeRequest,
		CommandCode: CommandRPCRequest,
		RequestID:   42,
		Timeout:     1000,
		ClassName:   []byte("Service"),
		Header:      []byte("h"),
		Content:     []byte("c"),
	}
	encoded, err := MarshalFrame(frame)
	if err != nil {
		b.Fatal(err)
	}
	decoder, err := NewDecoder()
	if err != nil {
		b.Fatal(err)
	}
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := decoder.Write(encoded); err != nil {
			b.Fatal(err)
		}
		got, err := decoder.Next()
		if err != nil || got == nil {
			b.Fatalf("Next = %v, %v", got, err)
		}
	}
}

func BenchmarkEncodeSmallFrames(b *testing.B) {
	frame := &Frame{
		Version:     ProtocolV2,
		Type:        TypeRequest,
		CommandCode: CommandRPCRequest,
		RequestID:   42,
		Timeout:     1000,
		ClassName:   []byte("Service"),
		Header:      []byte("h"),
		Content:     []byte("c"),
	}
	buf := make([]byte, 0, 128)
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		var err error
		buf, err = AppendFrame(buf[:0], frame)
		if err != nil {
			b.Fatal(err)
		}
	}
}

func marshalAll(t *testing.T, frames []*Frame) []byte {
	t.Helper()
	stream := make([]byte, 0, 256)
	var err error
	for _, frame := range frames {
		stream, err = AppendFrame(stream, frame)
		if err != nil {
			t.Fatal(err)
		}
	}
	return stream
}

func decodeAll(t *testing.T, stream []byte) []*Frame {
	t.Helper()
	decoder, err := NewDecoder()
	if err != nil {
		t.Fatal(err)
	}
	if _, err := decoder.Write(stream); err != nil {
		t.Fatal(err)
	}
	return drainDecoder(t, decoder)
}

func drainDecoder(t *testing.T, decoder *Decoder) []*Frame {
	t.Helper()
	var frames []*Frame
	for {
		frame, err := decoder.Next()
		if err != nil {
			t.Fatal(err)
		}
		if frame == nil {
			return frames
		}
		frames = append(frames, frame.Clone())
	}
}

func decodeMalformed(data []byte) (*Frame, error) {
	decoder, err := NewDecoder(WithMaxFrameSize(MaximumFrameSize))
	if err != nil {
		return nil, err
	}
	if _, err := decoder.Write(data); err != nil {
		return nil, err
	}
	return decoder.Next()
}

func assertFramesEqual(t *testing.T, expected, got []*Frame) {
	t.Helper()
	if len(expected) != len(got) {
		t.Fatalf("frame count = %d, want %d", len(got), len(expected))
	}
	for index := range expected {
		assertFrameEqual(t, expected[index], got[index])
	}
}

func assertFrameEqual(t *testing.T, expected, got *Frame) {
	t.Helper()
	if got == nil {
		t.Fatal("got nil frame")
	}
	assertFrameFields(expected, got)
	if !bytes.Equal(expected.ClassName, got.ClassName) {
		t.Fatalf("class name = %q, want %q", got.ClassName, expected.ClassName)
	}
	if !bytes.Equal(expected.Header, got.Header) {
		t.Fatalf("header = %q, want %q", got.Header, expected.Header)
	}
	if !bytes.Equal(expected.Content, got.Content) {
		t.Fatalf("content = %q, want %q", got.Content, expected.Content)
	}
}

func assertFrameFields(expected, got *Frame) {
	if expected.Version != got.Version ||
		expected.Type != got.Type ||
		expected.CommandCode != got.CommandCode ||
		expected.RequestID != got.RequestID ||
		expected.Timeout != got.Timeout ||
		expected.ResponseStatus != got.ResponseStatus ||
		expected.HasCRC != got.HasCRC {
		panic(fmt.Sprintf("frame fields mismatch: expected %+v, got %+v", expected, got))
	}
}
