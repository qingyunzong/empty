package ccsds_test

import (
	"bytes"
	"errors"
	"fmt"
	"io"
	"reflect"
	"sync"
	"testing"

	"prescreen.local/ps-1e74f9fd1f/ccsds"
)

type chunkReader struct {
	data  []byte
	pos   int
	chunk int
}

func (r *chunkReader) Read(p []byte) (int, error) {
	if len(p) == 0 {
		return 0, nil
	}
	if r.pos >= len(r.data) {
		return 0, io.EOF
	}
	limit := r.chunk
	if limit <= 0 {
		limit = 1
	}
	n := len(p)
	if n > limit {
		n = limit
	}
	if remaining := len(r.data) - r.pos; n > remaining {
		n = remaining
	}
	copy(p[:n], r.data[r.pos:r.pos+n])
	r.pos += n
	return n, nil
}

func wirePacket(apid uint16, flags ccsds.SequenceFlags, sequence uint16, secondary bool, data string) *ccsds.Packet {
	payload := []byte(data)
	return &ccsds.Packet{
		Header: ccsds.Header{
			Version:          0,
			PacketType:       0,
			SecondaryHeader:  secondary,
			APID:             apid,
			Flags:            flags,
			SequenceCount:    sequence,
			PacketDataLength: uint16(len(payload) - 1),
		},
		Data: payload,
	}
}

func mustEncode(t *testing.T, packets ...*ccsds.Packet) []byte {
	t.Helper()
	var buffer bytes.Buffer
	encoder := ccsds.NewEncoder(&buffer)
	if err := encoder.EncodeAll(packets); err != nil {
		t.Fatalf("encode packets: %v", err)
	}
	return buffer.Bytes()
}

func decodeRaw(t *testing.T, reader io.Reader) []*ccsds.Packet {
	t.Helper()
	decoder := ccsds.NewDecoder(reader)
	var packets []*ccsds.Packet
	for {
		packet, err := decoder.Next()
		if errors.Is(err, io.EOF) {
			return packets
		}
		if err != nil {
			t.Fatalf("Decoder.Next: %v", err)
		}
		packets = append(packets, packet)
	}
}

func collectMessages(reader io.Reader) ([]*ccsds.Message, error) {
	stream := ccsds.NewStream(reader)
	var messages []*ccsds.Message
	for {
		message, err := stream.Next()
		if errors.Is(err, io.EOF) {
			return messages, nil
		}
		if err != nil {
			return messages, err
		}
		messages = append(messages, message)
	}
}

func normalizedFirstHeader(packet *ccsds.Packet) ccsds.Header {
	header := packet.Header
	header.Flags = ccsds.FlagsUnsegmented
	return header
}

func goldenPackets() []*ccsds.Packet {
	return []*ccsds.Packet{
		wirePacket(1, ccsds.FlagsUnsegmented, 100, false, "A1-standalone-100"),
		wirePacket(2, ccsds.FlagsFirst, 200, true, "A2-first-"),
		wirePacket(3, ccsds.FlagsFirst, 16383, false, "A3-wrap-first-"),
		wirePacket(1, ccsds.FlagsUnsegmented, 101, false, "A1-standalone-101"),
		wirePacket(2, ccsds.FlagsContinuation, 201, true, "A2-middle-"),
		wirePacket(3, ccsds.FlagsContinuation, 0, false, "A3-wrap-middle-"),
		wirePacket(2, ccsds.FlagsLast, 202, true, "A2-last!"),
		wirePacket(3, ccsds.FlagsLast, 1, false, "A3-wrap-last"),
		wirePacket(1, ccsds.FlagsUnsegmented, 102, false, "A1-standalone-102"),
		wirePacket(4, ccsds.FlagsUnsegmented, 16383, false, "A4-wrap-standalone"),
		wirePacket(4, ccsds.FlagsUnsegmented, 0, false, "A4-wrap-after"),
		wirePacket(5, ccsds.FlagsFirst, 300, false, "A5-1-"),
		wirePacket(5, ccsds.FlagsContinuation, 301, false, "A5-2-"),
		wirePacket(5, ccsds.FlagsContinuation, 302, false, "A5-3-"),
		wirePacket(5, ccsds.FlagsLast, 303, false, "A5-end"),
	}
}

func goldenMessages(packets []*ccsds.Packet) []*ccsds.Message {
	return []*ccsds.Message{
		{APID: 1, Header: packets[0].Header, SegmentCount: 1, Data: []byte("A1-standalone-100")},
		{APID: 1, Header: packets[3].Header, SegmentCount: 1, Data: []byte("A1-standalone-101")},
		{
			APID:         2,
			Header:       normalizedFirstHeader(packets[1]),
			SegmentCount: 3,
			Data:         []byte("A2-first-A2-middle-A2-last!"),
		},
		{
			APID:         3,
			Header:       normalizedFirstHeader(packets[2]),
			SegmentCount: 3,
			Data:         []byte("A3-wrap-first-A3-wrap-middle-A3-wrap-last"),
		},
		{APID: 1, Header: packets[8].Header, SegmentCount: 1, Data: []byte("A1-standalone-102")},
		{APID: 4, Header: packets[9].Header, SegmentCount: 1, Data: []byte("A4-wrap-standalone")},
		{APID: 4, Header: packets[10].Header, SegmentCount: 1, Data: []byte("A4-wrap-after")},
		{
			APID:         5,
			Header:       normalizedFirstHeader(packets[11]),
			SegmentCount: 4,
			Data:         []byte("A5-1-A5-2-A5-3-A5-end"),
		},
	}
}

func TestPrimaryHeaderLayoutAndLengthBoundaries(t *testing.T) {
	header := ccsds.Header{
		Version:          0,
		PacketType:       1,
		SecondaryHeader:  true,
		APID:             0x0AB,
		Flags:            ccsds.FlagsLast,
		SequenceCount:    0x1234,
		PacketDataLength: 0x0102,
	}
	var raw [ccsds.PrimaryHeaderSize]byte
	if err := ccsds.MarshalHeader(header, raw[:]); err != nil {
		t.Fatalf("MarshalHeader: %v", err)
	}
	want := [6]byte{0x18, 0xAB, 0x92, 0x34, 0x01, 0x02}
	if raw != want {
		t.Fatalf("header bytes = % X, want % X", raw, want)
	}
	got, err := ccsds.UnmarshalHeader(raw[:])
	if err != nil {
		t.Fatalf("UnmarshalHeader: %v", err)
	}
	if !reflect.DeepEqual(got, header) {
		t.Fatalf("decoded header = %+v, want %+v", got, header)
	}

	minimum := ccsds.Header{PacketDataLength: 0}
	if minimum.DataFieldSize() != 1 || minimum.TotalSize() != ccsds.MinPacketSize {
		t.Fatalf("minimum size = data %d total %d", minimum.DataFieldSize(), minimum.TotalSize())
	}
	maximum := ccsds.Header{PacketDataLength: 0xFFFF}
	if maximum.DataFieldSize() != ccsds.MaxDataFieldSize || maximum.TotalSize() != ccsds.MaxPacketSize {
		t.Fatalf("maximum size = data %d total %d", maximum.DataFieldSize(), maximum.TotalSize())
	}
}

func TestDecoderFragmentationIdentical(t *testing.T) {
	wantPackets := goldenPackets()
	wire := mustEncode(t, wantPackets...)

	readers := []struct {
		name   string
		reader io.Reader
	}{
		{name: "whole-block", reader: bytes.NewReader(wire)},
		{name: "byte-by-byte", reader: &chunkReader{data: wire, chunk: 1}},
		{name: "chunk-2", reader: &chunkReader{data: wire, chunk: 2}},
		{name: "chunk-3", reader: &chunkReader{data: wire, chunk: 3}},
		{name: "chunk-5", reader: &chunkReader{data: wire, chunk: 5}},
		{name: "chunk-6", reader: &chunkReader{data: wire, chunk: 6}},
		{name: "chunk-7", reader: &chunkReader{data: wire, chunk: 7}},
		{name: "chunk-13", reader: &chunkReader{data: wire, chunk: 13}},
		{name: "chunk-64", reader: &chunkReader{data: wire, chunk: 64}},
		{name: "chunk-1024", reader: &chunkReader{data: wire, chunk: 1024}},
	}
	for _, tc := range readers {
		t.Run(tc.name, func(t *testing.T) {
			got := decodeRaw(t, tc.reader)
			if !reflect.DeepEqual(got, wantPackets) {
				t.Fatalf("decoded packet sequence differs for %s", tc.name)
			}
		})
	}
}

func TestReassemblerInterleavedWrapAndChunking(t *testing.T) {
	packets := goldenPackets()
	wire := mustEncode(t, packets...)
	wantMessages := goldenMessages(packets)

	whole, err := collectMessages(bytes.NewReader(wire))
	if err != nil {
		t.Fatalf("collect whole messages: %v", err)
	}
	if !reflect.DeepEqual(whole, wantMessages) {
		t.Fatalf("whole reassembly mismatch:\ngot  %+v\nwant %+v", whole, wantMessages)
	}

	for _, chunkSize := range []int{1, 2, 4, 8, 16, 32, 128, 512} {
		t.Run("chunks", func(t *testing.T) {
			got, err := collectMessages(&chunkReader{data: wire, chunk: chunkSize})
			if err != nil {
				t.Fatalf("chunk=%d reassembly: %v", chunkSize, err)
			}
			if !reflect.DeepEqual(got, wantMessages) {
				t.Fatalf("chunk=%d message sequence differs from whole-block result", chunkSize)
			}
		})
	}
}

func TestMaxPacketLengthBoundary(t *testing.T) {
	payload := bytes.Repeat([]byte{0x5A}, ccsds.MaxDataFieldSize)
	packet, err := ccsds.NewPacket(ccsds.APIDCount-1, ccsds.FlagsUnsegmented, ccsds.SequenceCountMask, payload)
	if err != nil {
		t.Fatalf("NewPacket maximum: %v", err)
	}
	wire, err := packet.MarshalBinary()
	if err != nil {
		t.Fatalf("MarshalBinary maximum: %v", err)
	}
	if len(wire) != ccsds.MaxPacketSize {
		t.Fatalf("wire length = %d, want %d", len(wire), ccsds.MaxPacketSize)
	}
	decoded, err := ccsds.DecodeAll(bytes.NewReader(wire))
	if err != nil {
		t.Fatalf("DecodeAll maximum: %v", err)
	}
	if len(decoded) != 1 || !bytes.Equal(decoded[0].Data, payload) {
		t.Fatalf("maximum payload round trip failed")
	}
}

func TestDecoderMalformedFramesAreIntercepted(t *testing.T) {
	t.Run("empty is clean EOF", func(t *testing.T) {
		decoder := ccsds.NewDecoder(bytes.NewReader(nil))
		packet, err := decoder.Next()
		if !errors.Is(err, io.EOF) || packet != nil {
			t.Fatalf("Next = %p, %v; want nil, io.EOF", packet, err)
		}
	})

	t.Run("short header", func(t *testing.T) {
		decoder := ccsds.NewDecoder(bytes.NewReader(make([]byte, 5)))
		_, err := decoder.Next()
		if !errors.Is(err, ccsds.ErrTruncated) {
			t.Fatalf("error = %v, want ErrTruncated", err)
		}
	})

	t.Run("truncated data", func(t *testing.T) {
		wire := []byte{0x00, 0x01, 0xC0, 0x01, 0x00, 0x64, 'a', 'b', 'c'}
		decoder := ccsds.NewDecoder(bytes.NewReader(wire))
		_, err := decoder.Next()
		if !errors.Is(err, ccsds.ErrTruncated) {
			t.Fatalf("error = %v, want ErrTruncated", err)
		}
	})

	t.Run("nonzero version rejected and stream resynchronizes", func(t *testing.T) {
		wire := []byte{0x20, 0x00, 0xC0, 0x00, 0x00, 0x00, 'Z'}
		decoder := ccsds.NewDecoder(bytes.NewReader(wire))
		_, err := decoder.Next()
		if !errors.Is(err, ccsds.ErrBadVersion) {
			t.Fatalf("error = %v, want ErrBadVersion", err)
		}
		if _, err := decoder.Next(); !errors.Is(err, io.EOF) {
			t.Fatalf("second Next error = %v, want io.EOF", err)
		}
	})

	t.Run("secondary header length conflict", func(t *testing.T) {
		cfg := ccsds.DefaultConfig()
		cfg.MinSecondaryHeaderLength = 4
		wire := []byte{0x08, 0x02, 0xC0, 0x05, 0x00, 0x01, 0xAA, 0xBB}
		decoder, err := ccsds.NewDecoderWithConfig(bytes.NewReader(wire), cfg)
		if err != nil {
			t.Fatal(err)
		}
		_, err = decoder.Next()
		if !errors.Is(err, ccsds.ErrSecondaryHeaderConflict) {
			t.Fatalf("error = %v, want ErrSecondaryHeaderConflict", err)
		}
	})

	t.Run("header data length mismatch", func(t *testing.T) {
		packet := &ccsds.Packet{
			Header: ccsds.Header{
				Version:          0,
				APID:             1,
				Flags:            ccsds.FlagsUnsegmented,
				SequenceCount:    1,
				PacketDataLength: 99,
			},
			Data: []byte("x"),
		}
		_, err := packet.MarshalBinary()
		if !errors.Is(err, ccsds.ErrLengthMismatch) {
			t.Fatalf("MarshalBinary error = %v, want ErrLengthMismatch", err)
		}
	})
}

func TestReassemblerStateSequenceAndLimits(t *testing.T) {
	pushError := func(t *testing.T, reassembler *ccsds.Reassembler, packet *ccsds.Packet, want error) {
		t.Helper()
		message, err := reassembler.Push(packet)
		if err == nil {
			t.Fatalf("Push returned message %+v; want error %v", message, want)
		}
		if message != nil {
			t.Fatalf("Push returned non-nil message %+v with error", message)
		}
		if !errors.Is(err, want) {
			t.Fatalf("Push error = %v; want errors.Is %v", err, want)
		}
	}

	t.Run("orphan continuation and last", func(t *testing.T) {
		reassembler := ccsds.NewReassembler()
		pushError(t, reassembler, wirePacket(9, ccsds.FlagsContinuation, 1, false, "c"), ccsds.ErrInvalidSequenceTransition)
		pushError(t, reassembler, wirePacket(9, ccsds.FlagsLast, 2, false, "l"), ccsds.ErrInvalidSequenceTransition)
	})

	t.Run("first while open resets and recovers", func(t *testing.T) {
		reassembler := ccsds.NewReassembler()
		if message, err := reassembler.Push(wirePacket(10, ccsds.FlagsFirst, 100, false, "one")); err != nil || message != nil {
			t.Fatalf("first Push = %+v, %v", message, err)
		}
		pushError(t, reassembler, wirePacket(10, ccsds.FlagsFirst, 101, false, "two"), ccsds.ErrInvalidSequenceTransition)
		if reassembler.ActiveAPIDs() != 0 {
			t.Fatalf("active APIDs = %d, want 0 after rejected transition", reassembler.ActiveAPIDs())
		}
		if message, err := reassembler.Push(wirePacket(10, ccsds.FlagsFirst, 102, false, "recovered")); err != nil || message != nil {
			t.Fatalf("recovery first Push = %+v, %v", message, err)
		}
		if reassembler.ActiveAPIDs() != 1 {
			t.Fatalf("active APIDs = %d, want 1", reassembler.ActiveAPIDs())
		}
	})

	t.Run("unsegmented while open", func(t *testing.T) {
		reassembler := ccsds.NewReassembler()
		if _, err := reassembler.Push(wirePacket(11, ccsds.FlagsFirst, 1, false, "a")); err != nil {
			t.Fatal(err)
		}
		pushError(t, reassembler, wirePacket(11, ccsds.FlagsUnsegmented, 2, false, "x"), ccsds.ErrInvalidSequenceTransition)
	})

	t.Run("segment header identity mismatch", func(t *testing.T) {
		reassembler := ccsds.NewReassembler()
		if _, err := reassembler.Push(wirePacket(12, ccsds.FlagsFirst, 1, false, "a")); err != nil {
			t.Fatal(err)
		}
		pushError(t, reassembler, wirePacket(12, ccsds.FlagsContinuation, 2, true, "b"), ccsds.ErrInconsistentSegmentHeader)
	})

	t.Run("sequence gap aborts transfer", func(t *testing.T) {
		reassembler := ccsds.NewReassembler()
		if _, err := reassembler.Push(wirePacket(13, ccsds.FlagsFirst, 10, false, "a")); err != nil {
			t.Fatal(err)
		}
		pushError(t, reassembler, wirePacket(13, ccsds.FlagsLast, 12, false, "b"), ccsds.ErrSequenceGap)
		if reassembler.ActiveAPIDs() != 0 {
			t.Fatal("gap did not abort open transfer")
		}
	})

	t.Run("wrap gap detected", func(t *testing.T) {
		reassembler := ccsds.NewReassembler()
		if _, err := reassembler.Push(wirePacket(14, ccsds.FlagsFirst, 16383, false, "a")); err != nil {
			t.Fatal(err)
		}
		pushError(t, reassembler, wirePacket(14, ccsds.FlagsLast, 2, false, "b"), ccsds.ErrSequenceGap)
	})

	t.Run("duplicate adjacent sequence", func(t *testing.T) {
		reassembler := ccsds.NewReassembler()
		packet := wirePacket(15, ccsds.FlagsUnsegmented, 7, false, "same")
		message, err := reassembler.Push(packet)
		if err != nil || message == nil || string(message.Data) != "same" {
			t.Fatalf("first Push = %+v, %v", message, err)
		}
		pushError(t, reassembler, packet, ccsds.ErrDuplicateSequence)
		pushError(t, reassembler, wirePacket(15, ccsds.FlagsUnsegmented, 7, false, "different"), ccsds.ErrDuplicateSequence)
	})

	t.Run("message size limit", func(t *testing.T) {
		cfg := ccsds.DefaultConfig()
		cfg.MaxMessageSize = 4
		cfg.MaxPendingBytes = 8
		reassembler, err := ccsds.NewReassemblerWithConfig(cfg)
		if err != nil {
			t.Fatal(err)
		}
		if _, err := reassembler.Push(wirePacket(20, ccsds.FlagsFirst, 1, false, "abcd")); err != nil {
			t.Fatal(err)
		}
		pushError(t, reassembler, wirePacket(20, ccsds.FlagsLast, 2, false, "e"), ccsds.ErrReassemblyLimit)
	})

	t.Run("pending byte budget", func(t *testing.T) {
		cfg := ccsds.DefaultConfig()
		cfg.MaxMessageSize = 4
		cfg.MaxPendingBytes = 8
		reassembler, err := ccsds.NewReassemblerWithConfig(cfg)
		if err != nil {
			t.Fatal(err)
		}
		if _, err := reassembler.Push(wirePacket(21, ccsds.FlagsFirst, 1, false, "aaaa")); err != nil {
			t.Fatal(err)
		}
		if _, err := reassembler.Push(wirePacket(22, ccsds.FlagsFirst, 1, false, "bbbb")); err != nil {
			t.Fatal(err)
		}
		pushError(t, reassembler, wirePacket(23, ccsds.FlagsFirst, 1, false, "c"), ccsds.ErrReassemblyLimit)
		if reassembler.PendingBytes() != 8 {
			t.Fatalf("PendingBytes = %d, want 8", reassembler.PendingBytes())
		}
	})

	t.Run("active APID limit", func(t *testing.T) {
		cfg := ccsds.DefaultConfig()
		cfg.MaxActiveAPIDs = 1
		reassembler, err := ccsds.NewReassemblerWithConfig(cfg)
		if err != nil {
			t.Fatal(err)
		}
		if _, err := reassembler.Push(wirePacket(30, ccsds.FlagsFirst, 1, false, "a")); err != nil {
			t.Fatal(err)
		}
		pushError(t, reassembler, wirePacket(31, ccsds.FlagsFirst, 1, false, "b"), ccsds.ErrReassemblyLimit)
	})
}

func TestConcurrentIndependentStreamsRaceFree(t *testing.T) {
	wire := mustEncode(t, goldenPackets()...)
	const goroutines = 16
	const iterations = 25

	var waitGroup sync.WaitGroup
	errorCh := make(chan error, goroutines*iterations)
	for goroutine := 0; goroutine < goroutines; goroutine++ {
		waitGroup.Add(1)
		go func(goroutine int) {
			defer waitGroup.Done()
			for iteration := 0; iteration < iterations; iteration++ {
				messages, err := collectMessages(&chunkReader{data: wire, chunk: 1 + (goroutine+iteration)%17})
				if err != nil {
					errorCh <- fmt.Errorf("goroutine=%d iteration=%d: %w", goroutine, iteration, err)
					return
				}
				if len(messages) != len(goldenMessages(goldenPackets())) {
					errorCh <- fmt.Errorf("goroutine=%d iteration=%d: got %d messages", goroutine, iteration, len(messages))
					return
				}
			}
		}(goroutine)
	}
	waitGroup.Wait()
	close(errorCh)
	for err := range errorCh {
		t.Error(err)
	}
}

func TestReassemblerBoundedAccounting(t *testing.T) {
	reassembler := ccsds.NewReassembler()
	for apid := uint16(0); apid < uint16(reassembler.Config().MaxActiveAPIDs); apid++ {
		packet := wirePacket(apid, ccsds.FlagsFirst, uint16(apid), false, "0123456789")
		if _, err := reassembler.Push(packet); err != nil {
			t.Fatalf("APID %d first: %v", apid, err)
		}
		if reassembler.PendingBytes() > reassembler.Config().MaxPendingBytes {
			t.Fatalf("pending bytes exceeded budget")
		}
	}
	if _, err := reassembler.Push(wirePacket(64, ccsds.FlagsFirst, 0, false, "overflow")); !errors.Is(err, ccsds.ErrReassemblyLimit) {
		t.Fatalf("APID beyond active limit error = %v", err)
	}
}
