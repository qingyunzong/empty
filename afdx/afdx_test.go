package afdx_test

import (
	"bytes"
	"encoding/binary"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"math/rand"
	"reflect"
	"sync"
	"testing"

	"prescreen.local/ps-675d8b6a85/afdx"
)

func mustEncode(t *testing.T, frame *afdx.Frame) []byte {
	t.Helper()
	encoded, err := afdx.EncodeFrame(frame)
	if err != nil {
		t.Fatalf("EncodeFrame(%+v) error: %v", frame, err)
	}
	return encoded
}

func writeFrame(t *testing.T, buffer *bytes.Buffer, frame *afdx.Frame) {
	t.Helper()
	buffer.Write(mustEncode(t, frame))
}

func equivalenceOptions() []afdx.Option {
	return []afdx.Option{
		afdx.WithMaxPayload(128),
		afdx.WithMaxVLID(2047),
		afdx.WithDedupWindow(16),
		afdx.WithStrictSequence(true),
	}
}

func newEquivalenceDecoder(t *testing.T) *afdx.StreamDecoder {
	t.Helper()
	decoder, err := afdx.NewStreamDecoder(equivalenceOptions()...)
	if err != nil {
		t.Fatalf("NewStreamDecoder: %v", err)
	}
	return decoder
}

func collect(t *testing.T, decoder *afdx.StreamDecoder, data []byte, mode string, seed int64) []*afdx.Record {
	t.Helper()
	var records []*afdx.Record

	switch mode {
	case "whole":
		records = append(records, decoder.Feed(data)...)
	case "byte":
		for _, b := range data {
			records = append(records, decoder.Feed([]byte{b})...)
		}
	case "random":
		rng := rand.New(rand.NewSource(seed))
		for pos := 0; pos < len(data); {
			chunkSize := 1 + rng.Intn(64)
			if pos+chunkSize > len(data) {
				chunkSize = len(data) - pos
			}
			records = append(records, decoder.Feed(data[pos:pos+chunkSize])...)
			pos += chunkSize
		}
	default:
		t.Fatalf("unknown feed mode %q", mode)
	}
	records = append(records, decoder.Flush()...)
	return records
}

func recordSignature(record *afdx.Record) string {
	if record == nil {
		return "<nil-record>"
	}
	if record.Err != nil {
		return fmt.Sprintf("E|%s|offset=%d|vlid=%d|seq=%d|len=%d|available=%d|%s",
			record.Err.Kind, record.Err.Offset, record.Err.VLID, record.Err.Sequence,
			record.Err.DeclaredLength, record.Err.Available, record.Err.Error())
	}
	return fmt.Sprintf("F|offset=%d|vlid=%d|seq=%d|channel=%s|payloadLen=%d|payload=%s|accepted=%v|dedup=%d|seqStatus=%s|seqValid=%v",
		record.Offset, record.Frame.VLID, record.Frame.Sequence, record.Frame.Channel,
		len(record.Frame.Payload), hex.EncodeToString(record.Frame.Payload),
		record.Dedup.Accepted, record.Dedup.Reason, record.Sequence.Status, record.Sequence.Valid)
}

func signatures(records []*afdx.Record) []string {
	result := make([]string, 0, len(records))
	for _, record := range records {
		result = append(result, recordSignature(record))
	}
	return result
}

func buildMixedStream(t *testing.T) []byte {
	t.Helper()
	var stream bytes.Buffer
	add := func(frame *afdx.Frame) { writeFrame(t, &stream, frame) }

	// Twenty redundant pairs on VL 100.
	for i := 0; i < 20; i++ {
		sequence := byte(i + 1)
		payload := []byte(fmt.Sprintf("vl100-%02d", i))
		add(&afdx.Frame{VLID: 100, Sequence: sequence, Channel: afdx.ChannelA, Payload: payload})
		add(&afdx.Frame{VLID: 100, Sequence: sequence, Channel: afdx.ChannelB, Payload: append([]byte(nil), payload...)})
	}

	// Legal AFDX wrap 254 -> 255 -> 1 -> 2.
	for _, sequence := range []byte{254, 255, 1, 2} {
		add(&afdx.Frame{VLID: 200, Sequence: sequence, Channel: afdx.ChannelA, Payload: []byte("wrap")})
	}

	// Illegal link prefix in an otherwise complete record.
	badPrefix := mustEncode(t, &afdx.Frame{
		VLID: 300, Sequence: 9, Channel: afdx.ChannelA, Payload: []byte("bad-prefix"),
	})
	badPrefix[0] ^= 0xff
	stream.Write(badPrefix)

	// VLID above the equivalence decoder's configured maximum.
	add(&afdx.Frame{
		VLID: 3000, Sequence: 3, Channel: afdx.ChannelA, Payload: []byte("vl-oob"),
	})

	// Declared payload length 129 while the configured maximum is 128.
	lengthHeader := make([]byte, afdx.HeaderSize)
	copy(lengthHeader, afdx.Magic[:])
	lengthHeader[4] = afdx.ProtocolVersion
	binary.BigEndian.PutUint16(lengthHeader[6:8], 100)
	lengthHeader[8] = 5
	lengthHeader[9] = byte(afdx.ChannelA)
	binary.BigEndian.PutUint16(lengthHeader[10:12], 129)
	stream.Write(lengthHeader)

	// Invalid redundancy channel byte.
	badChannel := mustEncode(t, &afdx.Frame{
		VLID: 101, Sequence: 3, Channel: afdx.ChannelA, Payload: []byte("bad-channel"),
	})
	badChannel[9] = 9
	stream.Write(badChannel)

	// Illegal AFDX wrap 255 -> 2, followed by legal recovery 2 -> 1? The
	// tracker records the rejected transition and the next ordinary step.
	for _, sequence := range []byte{254, 255, 2, 1} {
		add(&afdx.Frame{
			VLID: 77, Sequence: sequence, Channel: afdx.ChannelA, Payload: []byte("wrap-state"),
		})
	}

	// Final truncated frame: header declares 20 payload bytes but only 7 follow.
	truncated := mustEncode(t, &afdx.Frame{
		VLID: 102, Sequence: 4, Channel: afdx.ChannelB, Payload: make([]byte, 20),
	})
	stream.Write(truncated[:afdx.HeaderSize+7])

	return stream.Bytes()
}

func TestEncodeDecodeRoundTrip(t *testing.T) {
	payloads := [][]byte{
		nil,
		{},
		{0},
		bytes.Repeat([]byte{0x5a}, afdx.DefaultMaxPayloadSize),
		bytes.Repeat([]byte{0xa5}, 65535),
	}
	for _, payload := range payloads {
		frame := &afdx.Frame{
			VLID:     0xffff,
			Sequence: 255,
			Channel:  afdx.ChannelB,
			Payload:  payload,
		}
		encoded := mustEncode(t, frame)
		decoded, consumed, err := afdx.DecodeFrame(encoded)
		if err != nil {
			t.Fatalf("DecodeFrame: %v", err)
		}
		if consumed != len(encoded) {
			t.Fatalf("consumed=%d encoded=%d", consumed, len(encoded))
		}
		if decoded.VLID != frame.VLID || decoded.Sequence != frame.Sequence ||
			decoded.Channel != frame.Channel || !bytes.Equal(decoded.Payload, frame.Payload) {
			t.Fatalf("round trip mismatch: %+v vs %+v", decoded, frame)
		}
		if decoded.Size() != len(encoded) {
			t.Fatalf("Size=%d encoded=%d", decoded.Size(), len(encoded))
		}

		decoder, err := afdx.NewStreamDecoder(
			afdx.WithMaxPayload(65535),
			afdx.WithMaxVLID(0xffff),
		)
		if err != nil {
			t.Fatalf("NewStreamDecoder: %v", err)
		}
		records := collect(t, decoder, encoded, "whole", 0)
		if len(records) != 1 || records[0].Err != nil {
			t.Fatalf("stream records=%+v", records)
		}
		got, ok := records[0].AcceptedFrame()
		if !ok || !bytes.Equal(got.Payload, frame.Payload) {
			t.Fatalf("AcceptedFrame mismatch: %+v ok=%v", got, ok)
		}
	}

	prefix := []byte("outer-prefix-")
	frame := &afdx.Frame{VLID: 1, Sequence: 1, Channel: afdx.ChannelA, Payload: []byte("x")}
	combined, err := afdx.AppendFrame(prefix, frame)
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.HasPrefix(combined, prefix) {
		t.Fatal("AppendFrame did not preserve destination prefix")
	}
	if _, _, err := afdx.DecodeFrame(combined[len(prefix):]); err != nil {
		t.Fatalf("decode appended frame: %v", err)
	}
}

func TestFragmentationEquivalence(t *testing.T) {
	data := buildMixedStream(t)

	wholeDecoder := newEquivalenceDecoder(t)
	wholeSignatures := signatures(collect(t, wholeDecoder, data, "whole", 0))

	byteDecoder := newEquivalenceDecoder(t)
	byteSignatures := signatures(collect(t, byteDecoder, data, "byte", 0))
	if !reflect.DeepEqual(byteSignatures, wholeSignatures) {
		t.Fatalf("bytewise signatures differ from whole block\nwhole=%v\nbyte=%v",
			wholeSignatures, byteSignatures)
	}

	for seed := int64(1); seed <= 32; seed++ {
		decoder := newEquivalenceDecoder(t)
		randomSignatures := signatures(collect(t, decoder, data, "random", seed))
		if !reflect.DeepEqual(randomSignatures, wholeSignatures) {
			t.Fatalf("random seed %d signatures differ\nwhole=%v\nrandom=%v",
				seed, wholeSignatures, randomSignatures)
		}
	}

	if len(wholeSignatures) != 53 {
		t.Fatalf("expected 53 canonical records, got %d: %v", len(wholeSignatures), wholeSignatures)
	}

	var kinds []afdx.ErrorKind
	for _, record := range collect(t, newEquivalenceDecoder(t), data, "whole", 0) {
		if record.Err != nil {
			kinds = append(kinds, record.Err.Kind)
		}
	}
	expectedKinds := map[afdx.ErrorKind]int{
		afdx.KindBadPrefix:        1,
		afdx.KindVLIDOutOfRange:   1,
		afdx.KindLengthOutOfRange: 1,
		afdx.KindInvalidChannel:   1,
		afdx.KindIllegalSequence:  1,
		afdx.KindTruncated:        1,
	}
	counts := make(map[afdx.ErrorKind]int)
	for _, kind := range kinds {
		counts[kind]++
	}
	if !reflect.DeepEqual(counts, expectedKinds) {
		t.Fatalf("rejection counts=%v want %v", counts, expectedKinds)
	}
}

type deterministicChunkReader struct {
	data     []byte
	pos      int
	rng      *rand.Rand
	maxChunk int
}

func (r *deterministicChunkReader) Read(p []byte) (int, error) {
	if r.pos >= len(r.data) {
		return 0, io.EOF
	}
	chunkSize := 1 + r.rng.Intn(r.maxChunk)
	if chunkSize > len(p) {
		chunkSize = len(p)
	}
	if r.pos+chunkSize > len(r.data) {
		chunkSize = len(r.data) - r.pos
	}
	copy(p, r.data[r.pos:r.pos+chunkSize])
	r.pos += chunkSize
	return chunkSize, nil
}

func TestReaderChunkEquivalence(t *testing.T) {
	data := buildMixedStream(t)
	whole := newEquivalenceDecoder(t)
	want := signatures(collect(t, whole, data, "whole", 0))

	reader := &deterministicChunkReader{
		data:     data,
		rng:      rand.New(rand.NewSource(20261210)),
		maxChunk: 37,
	}
	decoder, err := afdx.NewDecoder(reader, equivalenceOptions()...)
	if err != nil {
		t.Fatalf("NewDecoder: %v", err)
	}

	var got []string
	for {
		record, err := decoder.Next()
		if errors.Is(err, io.EOF) {
			break
		}
		if err != nil {
			t.Fatalf("Next: %v", err)
		}
		got = append(got, recordSignature(record))
	}
	if !reflect.DeepEqual(got, want) {
		t.Fatalf("Reader chunk signatures differ\nwant=%v\ngot=%v", want, got)
	}
}

func TestChunkEquivalenceRandomMixedStreams(t *testing.T) {
	rng := rand.New(rand.NewSource(778899))
	options := []afdx.Option{
		afdx.WithMaxPayload(64),
		afdx.WithMaxVLID(127),
		afdx.WithDedupWindow(8),
		afdx.WithStrictSequence(true),
	}
	newDecoder := func() *afdx.StreamDecoder {
		decoder, err := afdx.NewStreamDecoder(options...)
		if err != nil {
			t.Fatalf("NewStreamDecoder: %v", err)
		}
		return decoder
	}

	for trial := 0; trial < 120; trial++ {
		var stream bytes.Buffer
		for i := 0; i < 32; i++ {
			if rng.Intn(4) == 0 {
				noise := make([]byte, rng.Intn(24))
				_, _ = rng.Read(noise)
				stream.Write(noise)
				continue
			}

			payload := make([]byte, rng.Intn(64))
			_, _ = rng.Read(payload)
			frame := &afdx.Frame{
				VLID:     uint16(rng.Intn(128)),
				Sequence: byte(rng.Intn(256)),
				Channel:  afdx.Channel(rng.Intn(2)),
				Payload:  payload,
			}
			encoded := mustEncode(t, frame)
			if rng.Intn(5) == 0 && len(encoded) > 0 {
				encoded[rng.Intn(len(encoded))] ^= byte(1 + rng.Intn(255))
			}
			stream.Write(encoded)
		}
		data := stream.Bytes()

		whole := signatures(collect(t, newDecoder(), data, "whole", 0))
		bytewise := signatures(collect(t, newDecoder(), data, "byte", 0))
		randomized := signatures(collect(t, newDecoder(), data, "random", int64(trial+1)))

		if !reflect.DeepEqual(bytewise, whole) {
			t.Fatalf("trial %d bytewise mismatch", trial)
		}
		if !reflect.DeepEqual(randomized, whole) {
			t.Fatalf("trial %d random chunks mismatch", trial)
		}
	}
}

func TestConfigMemoryBudgetEnforced(t *testing.T) {
	_, err := afdx.NewStreamDecoder(
		afdx.WithMaxMemory(1024),
		afdx.WithMaxVLID(0xffff),
		afdx.WithDedupWindow(256),
	)
	if !errors.Is(err, afdx.ErrMemoryLimit) {
		t.Fatalf("expected ErrMemoryLimit, got %v", err)
	}

	decoder, err := afdx.NewStreamDecoder(
		afdx.WithMaxMemory(64<<10),
		afdx.WithMaxVLID(63),
		afdx.WithDedupWindow(4),
		afdx.WithMaxPayload(128),
	)
	if err != nil {
		t.Fatalf("small bounded profile should construct: %v", err)
	}
	var stream bytes.Buffer
	for i := 0; i < 500; i++ {
		writeFrame(t, &stream, &afdx.Frame{
			VLID:     uint16(i % 64),
			Sequence: byte(i + 1),
			Channel:  afdx.Channel(i % 2),
			Payload:  bytes.Repeat([]byte("p"), 32),
		})
	}
	records := collect(t, decoder, stream.Bytes(), "random", 5)
	if len(records) != 500 {
		t.Fatalf("records=%d want 500", len(records))
	}
	if usage := decoder.MemoryUsage(); usage > 64<<10 {
		t.Fatalf("MemoryUsage=%d exceeds 64KiB", usage)
	}
}

func TestMalformedFramesStableRejection(t *testing.T) {
	t.Run("bad prefix", func(t *testing.T) {
		decoder, err := afdx.NewStreamDecoder()
		if err != nil {
			t.Fatal(err)
		}
		records := collect(t, decoder, []byte("BAD-LINK-PREFIX-DATA"), "whole", 0)
		if len(records) != 1 || records[0].Err == nil {
			t.Fatalf("records=%+v", records)
		}
		assertDecodeError(t, records[0].Err, afdx.KindBadPrefix, afdx.ErrBadPrefix, 0)
	})

	t.Run("vlid out of range", func(t *testing.T) {
		decoder, err := afdx.NewStreamDecoder(afdx.WithMaxVLID(10))
		if err != nil {
			t.Fatal(err)
		}
		data := mustEncode(t, &afdx.Frame{VLID: 11, Sequence: 1, Channel: afdx.ChannelA})
		records := collect(t, decoder, data, "whole", 0)
		if len(records) != 1 {
			t.Fatalf("records=%+v", records)
		}
		assertDecodeError(t, records[0].Err, afdx.KindVLIDOutOfRange, afdx.ErrVLIDOutOfRange, 0)
	})

	t.Run("length out of range", func(t *testing.T) {
		decoder, err := afdx.NewStreamDecoder(afdx.WithMaxPayload(16))
		if err != nil {
			t.Fatal(err)
		}
		header := make([]byte, afdx.HeaderSize)
		copy(header, afdx.Magic[:])
		header[4] = afdx.ProtocolVersion
		header[9] = byte(afdx.ChannelA)
		binary.BigEndian.PutUint16(header[10:12], 17)
		records := collect(t, decoder, header, "whole", 0)
		if len(records) != 1 {
			t.Fatalf("records=%+v", records)
		}
		assertDecodeError(t, records[0].Err, afdx.KindLengthOutOfRange, afdx.ErrLengthOutOfRange, 0)
	})

	t.Run("truncated payload", func(t *testing.T) {
		decoder, err := afdx.NewStreamDecoder()
		if err != nil {
			t.Fatal(err)
		}
		full := mustEncode(t, &afdx.Frame{
			VLID: 1, Sequence: 1, Channel: afdx.ChannelA, Payload: make([]byte, 32),
		})
		data := full[:afdx.HeaderSize+5]
		records := collect(t, decoder, data, "whole", 0)
		if len(records) != 1 || records[0].Err == nil {
			t.Fatalf("records=%+v", records)
		}
		assertDecodeError(t, records[0].Err, afdx.KindTruncated, afdx.ErrTruncated, 0)
		if records[0].Err.DeclaredLength != 32 || records[0].Err.Available != afdx.HeaderSize+5 {
			t.Fatalf("length fields=%+v", records[0].Err)
		}
	})

	t.Run("invalid channel", func(t *testing.T) {
		decoder, err := afdx.NewStreamDecoder()
		if err != nil {
			t.Fatal(err)
		}
		data := mustEncode(t, &afdx.Frame{VLID: 1, Sequence: 1, Channel: afdx.ChannelA})
		data[9] = 7
		records := collect(t, decoder, data, "byte", 0)
		if len(records) != 1 {
			t.Fatalf("records=%+v", records)
		}
		assertDecodeError(t, records[0].Err, afdx.KindInvalidChannel, afdx.ErrInvalidChannel, 0)
	})

	t.Run("illegal wrap", func(t *testing.T) {
		decoder, err := afdx.NewStreamDecoder()
		if err != nil {
			t.Fatal(err)
		}
		var stream bytes.Buffer
		writeFrame(t, &stream, &afdx.Frame{VLID: 9, Sequence: 255, Channel: afdx.ChannelA})
		writeFrame(t, &stream, &afdx.Frame{VLID: 9, Sequence: 2, Channel: afdx.ChannelA})
		records := collect(t, decoder, stream.Bytes(), "whole", 0)
		if len(records) != 2 || records[0].Err != nil || records[1].Err == nil {
			t.Fatalf("records=%+v", records)
		}
		assertDecodeError(t, records[1].Err, afdx.KindIllegalSequence, afdx.ErrIllegalSequence,
			int64(len(mustEncode(t, &afdx.Frame{VLID: 9, Sequence: 255, Channel: afdx.ChannelA}))))
	})
}

func assertDecodeError(t *testing.T, err *afdx.DecodeError, kind afdx.ErrorKind, sentinel error, offset int64) {
	t.Helper()
	if err == nil {
		t.Fatal("expected DecodeError")
	}
	if err.Kind != kind {
		t.Fatalf("kind=%q want %q (error=%v)", err.Kind, kind, err)
	}
	if !errors.Is(err, sentinel) {
		t.Fatalf("error %v does not wrap %v", err, sentinel)
	}
	if err.Offset != offset {
		t.Fatalf("offset=%d want %d", err.Offset, offset)
	}
}

func decodeSequences(t *testing.T, policy afdx.SequencePolicy, strict bool, sequences ...byte) []*afdx.Record {
	t.Helper()
	decoder, err := afdx.NewStreamDecoder(
		afdx.WithSequencePolicy(policy),
		afdx.WithStrictSequence(strict),
		afdx.WithMaxVLID(10),
	)
	if err != nil {
		t.Fatal(err)
	}
	var stream bytes.Buffer
	for _, sequence := range sequences {
		writeFrame(t, &stream, &afdx.Frame{
			VLID: 1, Sequence: sequence, Channel: afdx.ChannelA, Payload: []byte{sequence},
		})
	}
	return collect(t, decoder, stream.Bytes(), "whole", 0)
}

func TestSequenceWrapSemantics(t *testing.T) {
	legal := decodeSequences(t, afdx.SequenceAFDX, true, 254, 255, 1, 2)
	for i, record := range legal {
		if record.Err != nil {
			t.Fatalf("legal AFDX sequence %d rejected: %v", i, record.Err)
		}
	}
	if legal[1].Sequence.Status != afdx.SequenceOK || legal[2].Sequence.Status != afdx.SequenceWrapped {
		t.Fatalf("wrap statuses=%s,%s", legal[1].Sequence.Status, legal[2].Sequence.Status)
	}

	reset := decodeSequences(t, afdx.SequenceAFDX, true, 0, 1, 2)
	if reset[0].Sequence.Status != afdx.SequenceReset || reset[1].Sequence.Status != afdx.SequenceOK {
		t.Fatalf("reset statuses=%+v,%+v", reset[0].Sequence, reset[1].Sequence)
	}

	mod256 := decodeSequences(t, afdx.SequenceMod256, true, 255, 0)
	if mod256[1].Err != nil || mod256[1].Sequence.Status != afdx.SequenceWrapped {
		t.Fatalf("mod256 wrap records=%+v", mod256[1])
	}

	illegalMod := decodeSequences(t, afdx.SequenceMod256, true, 255, 1)
	if illegalMod[1].Err == nil || !errors.Is(illegalMod[1].Err, afdx.ErrIllegalSequence) {
		t.Fatalf("expected mod256 illegal wrap rejection: %+v", illegalMod[1])
	}

	nonStrict := decodeSequences(t, afdx.SequenceAFDX, false, 255, 2)
	if nonStrict[1].Err != nil || nonStrict[1].Sequence.Valid ||
		nonStrict[1].Sequence.Status != afdx.SequenceIllegalWrap {
		t.Fatalf("non-strict record=%+v", nonStrict[1])
	}
}

func TestRedundancyDeduplication(t *testing.T) {
	decoder, err := afdx.NewStreamDecoder()
	if err != nil {
		t.Fatal(err)
	}
	var stream bytes.Buffer
	payload := []byte("same avionics payload")
	writeFrame(t, &stream, &afdx.Frame{VLID: 5, Sequence: 42, Channel: afdx.ChannelA, Payload: payload})
	writeFrame(t, &stream, &afdx.Frame{VLID: 5, Sequence: 42, Channel: afdx.ChannelB, Payload: append([]byte(nil), payload...)})

	records := collect(t, decoder, stream.Bytes(), "whole", 0)
	if len(records) != 2 || records[0].Err != nil || records[1].Err != nil {
		t.Fatalf("records=%+v", records)
	}
	if !records[0].Dedup.Accepted || records[0].Dedup.Reason != afdx.DedupNew {
		t.Fatalf("first decision=%+v", records[0].Dedup)
	}
	if records[1].Dedup.Accepted || records[1].Dedup.Reason != afdx.DedupDuplicate {
		t.Fatalf("second decision=%+v", records[1].Dedup)
	}
	if records[1].Frame.Channel != afdx.ChannelB {
		t.Fatalf("duplicate channel=%s", records[1].Frame.Channel)
	}
}

func TestDedupWindowOverflowIsBounded(t *testing.T) {
	deduper, err := afdx.NewDeduper(4, 16)
	if err != nil {
		t.Fatal(err)
	}
	before := deduper.MemoryUsage()
	for sequence := byte(1); sequence <= 100; sequence++ {
		decision := deduper.Check(&afdx.Frame{VLID: 3, Sequence: sequence, Channel: afdx.ChannelA})
		if !decision.Accepted {
			t.Fatalf("sequence %d unexpectedly duplicate", sequence)
		}
	}
	after := deduper.MemoryUsage()
	if before != after {
		t.Fatalf("dedup memory grew: before=%d after=%d", before, after)
	}

	window, err := afdx.NewDeduper(4, 16)
	if err != nil {
		t.Fatal(err)
	}
	for _, sequence := range []byte{1, 2, 3, 4} {
		if !window.Check(&afdx.Frame{VLID: 0, Sequence: sequence}).Accepted {
			t.Fatalf("seed sequence %d rejected", sequence)
		}
	}
	if !window.Check(&afdx.Frame{VLID: 0, Sequence: 5}).Accepted {
		t.Fatal("sequence 5 should fill and evict")
	}
	if !window.Check(&afdx.Frame{VLID: 0, Sequence: 1}).Accepted {
		t.Fatal("evicted sequence 1 should be treated as new after window overflow")
	}
}

func TestDecoderContinuesAfterError(t *testing.T) {
	var stream bytes.Buffer
	stream.Write([]byte("XXXX"))
	writeFrame(t, &stream, &afdx.Frame{
		VLID: 1, Sequence: 1, Channel: afdx.ChannelA, Payload: []byte("recovered"),
	})
	decoder, err := afdx.NewDecoder(bytes.NewReader(stream.Bytes()))
	if err != nil {
		t.Fatal(err)
	}
	var frames, errorCount int
	for {
		frame, err := decoder.Decode()
		if errors.Is(err, io.EOF) {
			break
		}
		if err != nil {
			errorCount++
			continue
		}
		if frame != nil {
			frames++
		}
	}
	if errorCount != 1 || frames != 1 {
		t.Fatalf("errors=%d frames=%d, want 1/1", errorCount, frames)
	}
}

func TestConcurrentVirtualLinkDecoders(t *testing.T) {
	const links = 16
	const pairs = 32
	var wg sync.WaitGroup
	errorCh := make(chan error, links)
	streams := make([][]byte, links)

	for link := 0; link < links; link++ {
		vlid := uint16(link)
		var stream bytes.Buffer
		for i := 0; i < pairs; i++ {
			sequence := byte(i + 1)
			payload := []byte(fmt.Sprintf("payload-%d-%02d", vlid, i))
			writeFrame(t, &stream, &afdx.Frame{VLID: vlid, Sequence: sequence, Channel: afdx.ChannelA, Payload: payload})
			writeFrame(t, &stream, &afdx.Frame{VLID: vlid, Sequence: sequence, Channel: afdx.ChannelB, Payload: append([]byte(nil), payload...)})
		}
		streams[link] = stream.Bytes()

		wg.Add(1)
		go func(vlid uint16) {
			defer wg.Done()
			decoder, err := afdx.NewStreamDecoder(
				afdx.WithMaxVLID(uint16(links-1)),
				afdx.WithDedupWindow(pairs),
			)
			if err != nil {
				errorCh <- err
				return
			}
			records := collect(t, decoder, streams[vlid], "whole", 0)
			if len(records) != 2*pairs {
				errorCh <- fmt.Errorf("VL %d records=%d want %d", vlid, len(records), 2*pairs)
				return
			}
			accepted, duplicates, rejected := 0, 0, 0
			for _, record := range records {
				if record.Err != nil {
					rejected++
					continue
				}
				if record.Dedup.Accepted {
					accepted++
				} else {
					duplicates++
				}
			}
			if rejected != 0 || accepted != pairs || duplicates != pairs {
				errorCh <- fmt.Errorf("VL %d accepted=%d duplicates=%d rejected=%d",
					vlid, accepted, duplicates, rejected)
			}
		}(uint16(link))
	}

	wg.Wait()
	close(errorCh)
	for err := range errorCh {
		if err != nil {
			t.Error(err)
		}
	}
}

type channelResult struct {
	accepted   int
	duplicates int
	rejected   int
}

func TestSharedDeduperConcurrentChannels(t *testing.T) {
	deduper, err := afdx.NewDeduper(32, 10)
	if err != nil {
		t.Fatal(err)
	}
	results := make(chan channelResult, 2)
	var wg sync.WaitGroup
	var channelStreams [2][]byte
	var decoders [2]*afdx.StreamDecoder

	for index, channel := range []afdx.Channel{afdx.ChannelA, afdx.ChannelB} {
		var stream bytes.Buffer
		for i := 0; i < 32; i++ {
			writeFrame(t, &stream, &afdx.Frame{
				VLID: 7, Sequence: byte(i + 1), Channel: channel,
				Payload: []byte(fmt.Sprintf("channel-%s-%d", channel, i)),
			})
		}
		channelStreams[index] = stream.Bytes()
		decoder, err := afdx.NewStreamDecoder(afdx.WithDeduper(deduper))
		if err != nil {
			t.Fatalf("NewStreamDecoder shared: %v", err)
		}
		decoders[index] = decoder

		wg.Add(1)
		go func(index int, channel afdx.Channel) {
			defer wg.Done()
			records := collect(t, decoders[index], channelStreams[index], "random", int64(channel+1))
			result := channelResult{}
			for _, record := range records {
				if record.Err != nil {
					result.rejected++
					continue
				}
				if record.Dedup.Accepted {
					result.accepted++
				} else {
					result.duplicates++
				}
			}
			results <- result
		}(index, channel)
	}

	wg.Wait()
	close(results)
	var total channelResult
	for result := range results {
		total.accepted += result.accepted
		total.duplicates += result.duplicates
		total.rejected += result.rejected
	}
	if total.accepted != 32 || total.duplicates != 32 || total.rejected != 0 {
		t.Fatalf("shared deduper totals=%+v want accepted=32 duplicates=32 rejected=0", total)
	}
}

func TestDefaultMemoryBudgetAndBytewiseFeed(t *testing.T) {
	decoder, err := afdx.NewStreamDecoder()
	if err != nil {
		t.Fatal(err)
	}
	if decoder.MemoryLimit() != afdx.DefaultMaxMemory {
		t.Fatalf("default limit=%d", decoder.MemoryLimit())
	}

	var stream bytes.Buffer
	payload := bytes.Repeat([]byte{0x5a}, 64)
	for i := 0; i < 3000; i++ {
		writeFrame(t, &stream, &afdx.Frame{
			VLID:     uint16(i % 4096),
			Sequence: byte(i%255) + 1,
			Channel:  afdx.Channel(i % 2),
			Payload:  payload,
		})
	}
	data := stream.Bytes()
	for _, b := range data {
		decoder.Feed([]byte{b})
	}
	records := decoder.Flush()

	usage := decoder.MemoryUsage()
	if usage > afdx.DefaultMaxMemory {
		t.Fatalf("MemoryUsage=%d exceeds default budget %d", usage, afdx.DefaultMaxMemory)
	}
	if len(records) != 0 {
		t.Fatalf("bytewise complete stream produced final records=%d", len(records))
	}
	stats := decoder.Stats()
	if stats.InputBytes != int64(len(data)) {
		t.Fatalf("InputBytes=%d want %d", stats.InputBytes, len(data))
	}
	if stats.Frames != 3000 {
		t.Fatalf("Frames=%d want 3000", stats.Frames)
	}
}

func TestRandomAdversarialInputNoPanic(t *testing.T) {
	rng := rand.New(rand.NewSource(99))
	for trial := 0; trial < 100; trial++ {
		length := rng.Intn(4096)
		data := make([]byte, length)
		_, _ = rng.Read(data)

		decoder, err := afdx.NewStreamDecoder(
			afdx.WithMaxMemory(1<<20),
			afdx.WithMaxVLID(255),
			afdx.WithDedupWindow(8),
		)
		if err != nil {
			t.Fatal(err)
		}
		for pos := 0; pos < length; {
			chunkSize := 1 + rng.Intn(64)
			if pos+chunkSize > length {
				chunkSize = length - pos
			}
			decoder.Feed(data[pos : pos+chunkSize])
			pos += chunkSize
		}
		_ = decoder.Flush()
	}
}

func FuzzStreamDecoder(f *testing.F) {
	f.Add([]byte("AFDX\x01\x00\x00\x01\x01\x00\x00\x01x"))
	f.Add([]byte{0xff, 0xfe, 0xfd, 0xfc})
	f.Fuzz(func(t *testing.T, data []byte) {
		decoder, err := afdx.NewStreamDecoder(
			afdx.WithMaxMemory(1<<20),
			afdx.WithMaxVLID(255),
			afdx.WithDedupWindow(8),
		)
		if err != nil {
			t.Fatal(err)
		}
		records := decoder.Feed(data)
		records = append(records, decoder.Flush()...)
		_ = records
	})
}
