package mpegts

import (
	"bytes"
	"errors"
	"io"
	"math/rand"
	"reflect"
	"testing"
)

func newDeterministicRNG(seed int64) *rand.Rand { return rand.New(rand.NewSource(seed)) }

func buildSegmentationFixture(t *testing.T) []byte {
	t.Helper()
	var stream []byte
	appendPacket := func(raw []byte) { stream = append(stream, raw...) }

	payload0 := testPayload(PacketSize-headerSize, 0x10)
	appendPacket(buildTestPacket(t, PID(0x0100), 0x00, AdaptationPayloadOnly, nil, payload0))

	pcr := PCR{Base: 1000, Extension: 100, Reserved: 0x3f}
	adaptPCR := []byte{0x10}
	adaptPCR = pcr.appendTo(adaptPCR)
	adaptPCR = padStuffing(adaptPCR, maxAdaptationLength)
	appendPacket(buildTestPacket(t, PID(0x0000), 0x00, AdaptationFieldOnly, adaptPCR, nil))

	adaptPCRPayload := []byte{0x10}
	adaptPCRPayload = pcr.appendTo(adaptPCRPayload)
	payload2 := testPayload(PacketSize-5-len(adaptPCRPayload), 0x20)
	appendPacket(buildTestPacket(t, PID(0x0100), 0x01, AdaptationFieldAndPayload, adaptPCRPayload, payload2))

	corruptedSync := buildTestPacket(t, PID(0x0101), 0x00, AdaptationPayloadOnly,
		nil, testPayload(PacketSize-headerSize, 0x30))
	corruptedSync[0] = 0x00
	appendPacket(corruptedSync)

	payload4 := testPayload(PacketSize-headerSize, 0x40)
	appendPacket(buildTestPacket(t, PID(0x0101), 0x01, AdaptationPayloadOnly, nil, payload4))

	malformedAdaptation := make([]byte, PacketSize)
	malformedAdaptation[0] = SyncByte
	malformedAdaptation[1] = 0x01
	malformedAdaptation[2] = 0x02
	malformedAdaptation[3] = byte(AdaptationFieldAndPayload)<<4 | 0x02
	malformedAdaptation[4] = 200
	appendPacket(malformedAdaptation)

	payload6 := testPayload(PacketSize-headerSize, 0x60)
	appendPacket(buildTestPacket(t, PID(0x0102), 0x03, AdaptationPayloadOnly, nil, payload6))

	truncatedTail := make([]byte, 50)
	truncatedTail[0] = SyncByte
	for i := 1; i < len(truncatedTail); i++ {
		truncatedTail[i] = byte(i*3 + 1)
	}
	appendPacket(truncatedTail)

	return stream
}

func fixedChunks(data []byte, size int) [][]byte {
	var chunks [][]byte
	for offset := 0; offset < len(data); offset += size {
		end := offset + size
		if end > len(data) {
			end = len(data)
		}
		chunks = append(chunks, data[offset:end])
	}
	return chunks
}

func randomChunks(data []byte, rng *rand.Rand, maxSize int) [][]byte {
	var chunks [][]byte
	for offset := 0; offset < len(data); {
		size := 1 + rng.Intn(maxSize)
		if offset+size > len(data) {
			size = len(data) - offset
		}
		chunks = append(chunks, data[offset:offset+size])
		offset += size
	}
	return chunks
}

func collectDecoderEvents(t *testing.T, reader io.Reader) []*Event {
	t.Helper()
	decoder := NewDecoder(reader)
	return collectDecoder(t, decoder)
}

func collectDecoder(t *testing.T, decoder *Decoder) []*Event {
	t.Helper()
	var events []*Event
	for {
		event, err := decoder.NextEvent()
		if errors.Is(err, io.EOF) {
			return events
		}
		if err != nil {
			t.Fatalf("NextEvent failed: %v", err)
		}
		events = append(events, event)
	}
}

func TestStreamRejectionOffsetsAndOrder(t *testing.T) {
	stream := buildSegmentationFixture(t)
	result, err := ParseBytes(stream)
	if err != nil {
		t.Fatalf("ParseBytes: %v", err)
	}

	want := []struct {
		kind   EventType
		offset int64
		reason error
	}{
		{EventPacket, 0, nil},
		{EventPacket, 188, nil},
		{EventPacket, 376, nil},
		{EventRejection, 564, ErrSync},
		{EventPacket, 752, nil},
		{EventRejection, 940, ErrAdaptationLength},
		{EventPacket, 1128, nil},
		{EventRejection, 1316, ErrTruncated},
	}
	if len(result.Events) != len(want) {
		t.Fatalf("event count = %d, want %d: %+v", len(result.Events), len(want), result.Events)
	}
	for i, expected := range want {
		event := result.Events[i]
		if event.Type != expected.kind || event.Offset != expected.offset {
			t.Fatalf("event %d = type %d offset %d, want type %d offset %d",
				i, event.Type, event.Offset, expected.kind, expected.offset)
		}
		if expected.reason != nil {
			if event.Rejection == nil || !errors.Is(event.Rejection.Reason, expected.reason) {
				t.Fatalf("event %d rejection = %+v, want %v", i, event.Rejection, expected.reason)
			}
		} else if event.Packet == nil || event.Packet.Raw[0] != SyncByte {
			t.Fatalf("event %d did not contain a valid packet", i)
		}
	}

	if len(result.Packets) != 5 || len(result.Rejections) != 3 {
		t.Fatalf("packets=%d rejections=%d", len(result.Packets), len(result.Rejections))
	}
}

func TestChunkingEquivalence(t *testing.T) {
	stream := buildSegmentationFixture(t)
	baseline := collectEventFingerprints(ParseChunks([][]byte{stream}).Events)

	modes := map[string][][]byte{
		"whole":        {stream},
		"size-1":       fixedChunks(stream, 1),
		"size-2":       fixedChunks(stream, 2),
		"size-3":       fixedChunks(stream, 3),
		"size-7":       fixedChunks(stream, 7),
		"size-13":      fixedChunks(stream, 13),
		"size-64":      fixedChunks(stream, 64),
		"size-187":     fixedChunks(stream, 187),
		"size-188":     fixedChunks(stream, 188),
		"size-189":     fixedChunks(stream, 189),
		"random-16":    randomChunks(stream, newDeterministicRNG(1), 16),
		"random-64":    randomChunks(stream, newDeterministicRNG(2), 64),
		"random-512":   randomChunks(stream, newDeterministicRNG(3), 512),
		"byte-by-byte": fixedChunks(stream, 1),
	}

	for name, chunks := range modes {
		t.Run(name, func(t *testing.T) {
			got := collectEventFingerprints(ParseChunks(chunks).Events)
			if !reflect.DeepEqual(got, baseline) {
				t.Fatalf("chunk mode %s produced different events\nwant: %+v\ngot:  %+v",
					name, baseline, got)
			}
		})
	}

	t.Run("decoder-chunk-reader", func(t *testing.T) {
		for _, chunks := range [][][]byte{
			fixedChunks(stream, 1),
			randomChunks(stream, newDeterministicRNG(7), 37),
		} {
			events := collectDecoderEvents(t, NewChunkReader(chunks))
			got := collectEventFingerprints(events)
			if !reflect.DeepEqual(got, baseline) {
				t.Fatalf("Decoder chunk reader differs from baseline")
			}
		}
	})
}

func TestDecoderSinglePacketAndEOF(t *testing.T) {
	payload := testPayload(PacketSize-headerSize, 0x55)
	raw := buildTestPacket(t, PID(0x0100), 0x00, AdaptationPayloadOnly, nil, payload)
	decoder := NewDecoder(bytes.NewReader(raw))
	packet, err := decoder.Next()
	if err != nil {
		t.Fatalf("Next: %v", err)
	}
	if !bytes.Equal(packet.Raw[:], raw) {
		t.Fatal("decoded packet raw mismatch")
	}
	if _, err := decoder.Next(); !errors.Is(err, io.EOF) {
		t.Fatalf("second Next error = %v, want io.EOF", err)
	}
}

func TestDecoderMemoryBudget(t *testing.T) {
	defaultDecoder := NewDecoder(bytes.NewReader(nil))
	if cap(defaultDecoder.readBuf) > DefaultMaxMemoryBytes {
		t.Fatalf("default read buffer capacity %d exceeds %d",
			cap(defaultDecoder.readBuf), DefaultMaxMemoryBytes)
	}

	limited := NewDecoder(bytes.NewReader(nil),
		WithReadBufferSize(1<<20), WithMemoryLimit(256<<10))
	if cap(limited.readBuf) != 256<<10 {
		t.Fatalf("limited read buffer cap = %d, want %d", cap(limited.readBuf), 256<<10)
	}

	parser := NewParser()
	parser.Feed(buildSegmentationFixture(t)[:100])
	if len(parser.carry) > PacketSize {
		t.Fatalf("parser carry = %d bytes, exceeds one packet", len(parser.carry))
	}

	stream := buildSegmentationFixture(t)
	tinyDecoder := NewDecoder(bytes.NewReader(stream), WithMemoryLimit(16))
	if cap(tinyDecoder.readBuf) != 16 {
		t.Fatalf("tiny read buffer cap = %d, want 16", cap(tinyDecoder.readBuf))
	}
	tinyEvents := collectDecoder(t, tinyDecoder)
	baselineResult, err := ParseBytes(stream)
	if err != nil {
		t.Fatalf("ParseBytes baseline: %v", err)
	}
	baseline := collectEventFingerprints(baselineResult.Events)
	if got := collectEventFingerprints(tinyEvents); !reflect.DeepEqual(got, baseline) {
		t.Fatal("tiny memory limit produced different stream events")
	}
}
