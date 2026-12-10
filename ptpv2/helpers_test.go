package ptpv2_test

import (
	"bytes"
	"encoding/binary"
	"errors"
	"io"
	"math/rand"
	"testing"

	"prescreen.local/ps-c827910a5b/ptpv2"
)

var mixedTypes = []ptpv2.MessageType{
	ptpv2.MessageSync,
	ptpv2.MessageFollowUp,
	ptpv2.MessageDelayReq,
	ptpv2.MessageDelayResp,
	ptpv2.MessageAnnounce,
}

func clockIdentityForDomain(domain uint8) ptpv2.ClockIdentity {
	return ptpv2.ClockIdentity{0x00, 0x11, 0x22, 0x33, domain, 0x55, 0x66, 0x77}
}

func controlFieldForType(messageType ptpv2.MessageType) uint8 {
	switch messageType {
	case ptpv2.MessageSync:
		return 0x00
	case ptpv2.MessageDelayReq:
		return 0x01
	case ptpv2.MessageFollowUp:
		return 0x02
	case ptpv2.MessageDelayResp:
		return 0x03
	case ptpv2.MessageAnnounce:
		return 0x05
	default:
		return 0x0f
	}
}

func deterministicBytes(length int, seed byte) []byte {
	value := make([]byte, length)
	for index := range value {
		value[index] = seed + byte(index*31+index>>2)
	}
	return value
}

func buildSampleMessage(messageType ptpv2.MessageType, domain uint8, sequence uint16) *ptpv2.Message {
	message := ptpv2.NewMessage(messageType)
	header := &message.Header
	header.TransportSpecific = 1
	header.DomainNumber = domain
	header.ReservedOctet5 = 0x5a
	header.Flags = 0x0200 | uint16(domain)<<4 | uint16(sequence&0x000f)
	header.CorrectionField = -int64(1_000_000 + uint32(sequence)*17)
	header.Reserved16 = [4]byte{0x10, 0x20, 0x30, 0x40}
	header.SourcePort.ClockIdentity = clockIdentityForDomain(domain)
	header.SourcePort.PortNumber = 319
	header.SequenceID = sequence
	header.ControlField = controlFieldForType(messageType)
	header.LogMessageInterval = -3

	timestamp := ptpv2.Timestamp{
		Seconds:     uint64(1_700_000_000 + uint32(sequence)),
		Nanoseconds: 123_456_789 + uint32(sequence)*1000,
	}
	switch messageType {
	case ptpv2.MessageSync, ptpv2.MessageDelayReq:
		message.OriginTimestamp = timestamp
	case ptpv2.MessageFollowUp:
		message.PreciseOriginTimestamp = timestamp
	case ptpv2.MessageDelayResp:
		message.ReceiveTimestamp = timestamp
		message.RequestingPortIdentity = ptpv2.PortIdentity{
			ClockIdentity: clockIdentityForDomain(domain ^ 0x0f),
			PortNumber:    uint16(1000 + sequence%100),
		}
	case ptpv2.MessageAnnounce:
		message.Announce = ptpv2.AnnounceBody{
			OriginTimestamp:      timestamp,
			CurrentUTCOffset:     -37,
			Reserved:             0x00,
			GrandmasterPriority1: 128,
			ClockQuality:         ptpv2.ClockQuality{ClockClass: 6, ClockAccuracy: 0x22, OffsetScaledLogVariance: 0x1234},
			GrandmasterPriority2: 128,
			GrandmasterIdentity:  clockIdentityForDomain(domain),
			StepsRemoved:         uint16(sequence % 10),
			TimeSource:           0x20,
		}
	}

	message.TLVs = append(message.TLVs, ptpv2.TLV{
		Type:  0x0003,
		Value: deterministicBytes(16+int(sequence%3)*2, byte(sequence&0xff)),
	})
	if messageType == ptpv2.MessageAnnounce || sequence%2 == 0 {
		message.TLVs = append(message.TLVs, ptpv2.TLV{
			Type:  0x0008,
			Value: deterministicBytes(20, byte(sequence>>8)),
		})
	}
	return message
}

func mustEncodeMessage(tb testing.TB, message *ptpv2.Message) []byte {
	tb.Helper()
	frame, err := ptpv2.EncodeMessage(message)
	if err != nil {
		tb.Fatalf("EncodeMessage failed: %v", err)
	}
	return frame
}

func buildMixedStream(frameCount int) []byte {
	stream := make([]byte, 0, frameCount*80)
	for index := 0; index < frameCount; index++ {
		messageType := mixedTypes[index%len(mixedTypes)]
		domain := uint8(index % 7)
		message := buildSampleMessage(messageType, domain, uint16(index))
		var err error
		stream, err = ptpv2.AppendMessage(stream, message)
		if err != nil {
			panic(err)
		}
	}
	return stream
}

func buildDomainStream(domain uint8, frameCount int) []byte {
	stream := make([]byte, 0, frameCount*96)
	for index := 0; index < frameCount; index++ {
		messageType := mixedTypes[index%len(mixedTypes)]
		message := buildSampleMessage(messageType, domain, uint16(index))
		var err error
		stream, err = ptpv2.AppendMessage(stream, message)
		if err != nil {
			panic(err)
		}
	}
	return stream
}

func splitPTPFrames(tb testing.TB, stream []byte) [][]byte {
	tb.Helper()
	frames := make([][]byte, 0)
	for len(stream) > 0 {
		if len(stream) < 4 {
			tb.Fatalf("stream ends with %d bytes before length field", len(stream))
		}
		length := int(binary.BigEndian.Uint16(stream[2:4]))
		if length < ptpv2.HeaderSize || length > len(stream) {
			tb.Fatalf("invalid frame length %d with %d stream bytes", length, len(stream))
		}
		frames = append(frames, stream[:length])
		stream = stream[length:]
	}
	return frames
}

func chunkFixed(data []byte, size int) [][]byte {
	chunks := make([][]byte, 0, (len(data)+size-1)/size)
	for len(data) > 0 {
		length := size
		if length > len(data) {
			length = len(data)
		}
		chunks = append(chunks, data[:length])
		data = data[length:]
	}
	return chunks
}

func chunkRandom(data []byte, seed int64, maximumSize int) [][]byte {
	random := rand.New(rand.NewSource(seed))
	chunks := make([][]byte, 0)
	for len(data) > 0 {
		length := 1 + random.Intn(maximumSize)
		if length > len(data) {
			length = len(data)
		}
		chunks = append(chunks, data[:length])
		data = data[length:]
	}
	return chunks
}

type streamRun struct {
	messages []*ptpv2.Message
	err      error
}

func runChunks(tb testing.TB, data []byte, chunks [][]byte, options ...ptpv2.Option) streamRun {
	tb.Helper()
	decoder, err := ptpv2.NewStreamDecoder(options...)
	if err != nil {
		tb.Fatalf("NewStreamDecoder failed: %v", err)
	}

	var messages []*ptpv2.Message
	var firstError error
	for _, chunk := range chunks {
		decoded, feedErr := decoder.Feed(chunk)
		messages = append(messages, decoded...)
		if feedErr != nil {
			firstError = feedErr
			break
		}
	}
	if firstError == nil {
		finished, finishErr := decoder.Finish()
		messages = append(messages, finished...)
		if finishErr != nil {
			firstError = finishErr
		}
	}
	return streamRun{messages: messages, err: firstError}
}

func reencodeMessages(tb testing.TB, messages []*ptpv2.Message) []byte {
	tb.Helper()
	var encoded []byte
	for _, message := range messages {
		frame, err := ptpv2.EncodeMessage(message)
		if err != nil {
			tb.Fatalf("re-encode failed: %v", err)
		}
		encoded = append(encoded, frame...)
	}
	return encoded
}

func assertSameStreamOutcome(tb testing.TB, baseline streamRun, candidate streamRun) {
	tb.Helper()
	if (baseline.err == nil) != (candidate.err == nil) {
		tb.Fatalf("error presence differs: baseline=%v candidate=%v", baseline.err, candidate.err)
	}
	if baseline.err != nil {
		if baseline.err.Error() != candidate.err.Error() {
			tb.Fatalf("error text differs:\nbaseline: %s\ncandidate: %s", baseline.err, candidate.err)
		}
		var baselineParse *ptpv2.ParseError
		var candidateParse *ptpv2.ParseError
		if ok := errors.As(baseline.err, &baselineParse); !ok {
			tb.Fatalf("baseline error is not *ParseError: %T", baseline.err)
		}
		if ok := errors.As(candidate.err, &candidateParse); !ok {
			tb.Fatalf("candidate error is not *ParseError: %T", candidate.err)
		}
		if baselineParse.Kind != candidateParse.Kind || baselineParse.Offset != candidateParse.Offset {
			tb.Fatalf("error point differs: baseline=(%s,%d) candidate=(%s,%d)",
				baselineParse.Kind, baselineParse.Offset, candidateParse.Kind, candidateParse.Offset)
		}
	}
	if len(baseline.messages) != len(candidate.messages) {
		tb.Fatalf("message count differs: baseline=%d candidate=%d",
			len(baseline.messages), len(candidate.messages))
	}
	baselineBytes := reencodeMessages(tb, baseline.messages)
	candidateBytes := reencodeMessages(tb, candidate.messages)
	if !bytes.Equal(baselineBytes, candidateBytes) {
		tb.Fatalf("decoded message sequence differs after re-encoding")
	}
}

type randomChunkReader struct {
	data    []byte
	pos     int
	random  *rand.Rand
	maxSize int
}

func (reader *randomChunkReader) Read(p []byte) (int, error) {
	if reader.pos >= len(reader.data) {
		return 0, io.EOF
	}
	length := 1 + reader.random.Intn(reader.maxSize)
	if length > len(p) {
		length = len(p)
	}
	remaining := len(reader.data) - reader.pos
	if length > remaining {
		length = remaining
	}
	copy(p, reader.data[reader.pos:reader.pos+length])
	reader.pos += length
	return length, nil
}
