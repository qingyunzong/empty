package ptpv2_test

import (
	"bytes"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"math/rand"
	"sync"
	"testing"

	"prescreen.local/ps-c827910a5b/ptpv2"
)

type chunkStrategy struct {
	name  string
	split func([]byte) [][]byte
}

func equivalenceStrategies() []chunkStrategy {
	return []chunkStrategy{
		{name: "whole", split: func(data []byte) [][]byte { return [][]byte{data} }},
		{name: "byte", split: func(data []byte) [][]byte { return chunkFixed(data, 1) }},
		{name: "fixed-2", split: func(data []byte) [][]byte { return chunkFixed(data, 2) }},
		{name: "fixed-13", split: func(data []byte) [][]byte { return chunkFixed(data, 13) }},
		{name: "fixed-64", split: func(data []byte) [][]byte { return chunkFixed(data, 64) }},
		{name: "random-seed-1", split: func(data []byte) [][]byte { return chunkRandom(data, 1, 16) }},
		{name: "random-seed-2", split: func(data []byte) [][]byte { return chunkRandom(data, 2, 64) }},
		{name: "random-seed-3", split: func(data []byte) [][]byte { return chunkRandom(data, 3, 128) }},
	}
}

func oddTLVFixture(t *testing.T) []byte {
	t.Helper()
	syncFrame := mustEncodeMessage(t, buildSampleMessage(ptpv2.MessageSync, 0, 1))
	frame := make([]byte, 49)
	copy(frame, syncFrame[:44])
	binary.BigEndian.PutUint16(frame[2:4], 49)
	frame[44], frame[45] = 0x00, 0x03
	binary.BigEndian.PutUint16(frame[46:48], 1)
	frame[48] = 0xaa
	return frame
}

func shortLengthFixture(t *testing.T) []byte {
	t.Helper()
	syncFrame := mustEncodeMessage(t, buildSampleMessage(ptpv2.MessageSync, 0, 1))
	frame := make([]byte, 34)
	copy(frame, syncFrame[:34])
	binary.BigEndian.PutUint16(frame[2:4], 33)
	return frame
}

func badVersionFixture(t *testing.T) []byte {
	t.Helper()
	frame := mustEncodeMessage(t, buildSampleMessage(ptpv2.MessageSync, 0, 1))
	frame[1] = 0x01
	return frame
}

func TestChunkingEquivalence(t *testing.T) {
	syncFrame := mustEncodeMessage(t, buildSampleMessage(ptpv2.MessageSync, 0, 1))
	followUpFrame := mustEncodeMessage(t, buildSampleMessage(ptpv2.MessageFollowUp, 1, 2))
	announceFrame := mustEncodeMessage(t, buildSampleMessage(ptpv2.MessageAnnounce, 2, 3))
	delayRespFrame := mustEncodeMessage(t, buildSampleMessage(ptpv2.MessageDelayResp, 3, 4))

	oddStream := append(append(append([]byte{}, syncFrame...), oddTLVFixture(t)...), followUpFrame...)
	shortLengthStream := append(append([]byte{}, syncFrame...), shortLengthFixture(t)...)
	badVersionStream := append(append([]byte{}, syncFrame...), badVersionFixture(t)...)
	truncatedTailStream := append(append([]byte{}, announceFrame...), delayRespFrame[:27]...)

	cases := []struct {
		name string
		data []byte
	}{
		{name: "mixed-valid", data: buildMixedStream(123)},
		{name: "odd-tlv-error", data: oddStream},
		{name: "short-length-error", data: shortLengthStream},
		{name: "bad-version-error", data: badVersionStream},
		{name: "truncated-tail", data: truncatedTailStream},
	}

	for _, testCase := range cases {
		testCase := testCase
		t.Run(testCase.name, func(t *testing.T) {
			baseline := runChunks(t, testCase.data, [][]byte{testCase.data})
			for _, strategy := range equivalenceStrategies() {
				strategy := strategy
				t.Run(strategy.name, func(t *testing.T) {
					chunks := strategy.split(testCase.data)
					candidate := runChunks(t, testCase.data, chunks)
					assertSameStreamOutcome(t, baseline, candidate)
				})
			}
		})
	}
}

func TestRandomReaderMatchesWholeStream(t *testing.T) {
	stream := buildMixedStream(300)
	reader := &randomChunkReader{data: stream, random: rand.New(rand.NewSource(99)), maxSize: 5}
	frameReader, err := ptpv2.NewReader(reader)
	if err != nil {
		t.Fatalf("NewReader: %v", err)
	}

	var messages []*ptpv2.Message
	for {
		message, nextErr := frameReader.Next()
		if errors.Is(nextErr, io.EOF) {
			break
		}
		if nextErr != nil {
			t.Fatalf("Next failed: %v", nextErr)
		}
		messages = append(messages, message)
	}
	if len(messages) != 300 {
		t.Fatalf("decoded %d messages, want 300", len(messages))
	}
	if encoded := reencodeMessages(t, messages); !bytes.Equal(encoded, stream) {
		t.Fatal("random Reader sequence does not reproduce stream")
	}

	all, err := ptpv2.DecodeStream(bytes.NewReader(stream))
	if err != nil {
		t.Fatalf("DecodeStream: %v", err)
	}
	if len(all) != 300 {
		t.Fatalf("DecodeStream got %d messages", len(all))
	}
}

func TestConcurrentClockDomains(t *testing.T) {
	const domainCount = 24
	const framesPerDomain = 120

	var waitGroup sync.WaitGroup
	errorChannel := make(chan error, domainCount+8)

	for domain := 0; domain < domainCount; domain++ {
		waitGroup.Add(1)
		go func(domain int) {
			defer waitGroup.Done()
			stream := buildDomainStream(uint8(domain), framesPerDomain)
			decoder := ptpv2.MustNewStreamDecoder()
			chunks := chunkRandom(stream, int64(domain+100), 47)
			count := 0
			for _, chunk := range chunks {
				messages, err := decoder.Feed(chunk)
				if err != nil {
					errorChannel <- fmt.Errorf("domain %d feed: %w", domain, err)
					return
				}
				for _, message := range messages {
					if message.Header.DomainNumber != uint8(domain) {
						errorChannel <- fmt.Errorf("domain mismatch: got %d want %d",
							message.Header.DomainNumber, domain)
						return
					}
				}
				count += len(messages)
			}
			finished, err := decoder.Finish()
			if err != nil {
				errorChannel <- fmt.Errorf("domain %d finish: %w", domain, err)
				return
			}
			count += len(finished)
			if count != framesPerDomain {
				errorChannel <- fmt.Errorf("domain %d decoded %d frames, want %d",
					domain, count, framesPerDomain)
			}
		}(domain)
	}

	sharedFrames := splitPTPFrames(t, buildMixedStream(500))
	for worker := 0; worker < 8; worker++ {
		waitGroup.Add(1)
		go func(worker int) {
			defer waitGroup.Done()
			for iteration := 0; iteration < 2000; iteration++ {
				frame := sharedFrames[(iteration+worker)%len(sharedFrames)]
				message, err := ptpv2.DecodeMessage(frame)
				if err != nil {
					errorChannel <- fmt.Errorf("one-shot worker %d iteration %d: %w", worker, iteration, err)
					return
				}
				if message == nil || message.Header.Type.String() == "" {
					errorChannel <- fmt.Errorf("one-shot worker %d returned empty message", worker)
					return
				}
			}
		}(worker)
	}

	waitGroup.Wait()
	close(errorChannel)
	for err := range errorChannel {
		if err != nil {
			t.Error(err)
		}
	}
}

func TestStreamMemoryLimit(t *testing.T) {
	if ptpv2.DefaultMaxMemory != 4<<20 {
		t.Fatalf("DefaultMaxMemory=%d, want 4 MiB", ptpv2.DefaultMaxMemory)
	}

	decoder, err := ptpv2.NewStreamDecoder(
		ptpv2.WithMaxMemory(2048),
		ptpv2.WithMaxFrameSize(1024),
	)
	if err != nil {
		t.Fatalf("NewStreamDecoder: %v", err)
	}

	header := make([]byte, 4)
	header[1] = 0x02
	binary.BigEndian.PutUint16(header[2:4], 1024)
	for chunkIndex := 0; chunkIndex < 8; chunkIndex++ {
		chunk := make([]byte, 100)
		if chunkIndex == 0 {
			copy(chunk, header)
		}
		if _, err := decoder.Feed(chunk); err != nil {
			t.Fatalf("chunk %d rejected: %v", chunkIndex, err)
		}
		if decoder.BufferedBytes() > 2048 || decoder.BufferedCapacity() > 2048 {
			t.Fatalf("memory bound violated: bytes=%d capacity=%d",
				decoder.BufferedBytes(), decoder.BufferedCapacity())
		}
	}

	_, err = decoder.Feed(make([]byte, 1500))
	var parseErr *ptpv2.ParseError
	if !errors.As(err, &parseErr) || parseErr.Kind != ptpv2.KindMemoryLimit {
		t.Fatalf("expected KindMemoryLimit, got %v", err)
	}
	if !errors.Is(err, ptpv2.ErrMemoryLimit) {
		t.Fatalf("memory error does not wrap ErrMemoryLimit: %v", err)
	}

	decoder.Reset()
	if decoder.BufferedBytes() != 0 || decoder.BufferedCapacity() != 0 {
		t.Fatal("Reset did not release retained buffer")
	}
	stream := buildDomainStream(9, 20)
	messages := 0
	for _, chunk := range chunkFixed(stream, 128) {
		decoded, feedErr := decoder.Feed(chunk)
		if feedErr != nil {
			t.Fatalf("post-reset feed failed: %v", feedErr)
		}
		messages += len(decoded)
	}
	finished, err := decoder.Finish()
	if err != nil {
		t.Fatalf("post-reset finish: %v", err)
	}
	messages += len(finished)
	if messages != 20 {
		t.Fatalf("post-reset decoded %d messages, want 20", messages)
	}
}

func TestInvalidDecoderOptions(t *testing.T) {
	if _, err := ptpv2.NewStreamDecoder(ptpv2.WithMaxMemory(10)); err == nil {
		t.Fatal("expected MaxMemory below HeaderSize to fail")
	}
	if _, err := ptpv2.NewStreamDecoder(
		ptpv2.WithMaxMemory(100),
		ptpv2.WithMaxFrameSize(200),
	); err == nil {
		t.Fatal("expected MaxMemory below MaxFrameSize to fail")
	}
	if _, err := ptpv2.NewStreamDecoder(ptpv2.WithMaxFrameSize(1_000_000)); err == nil {
		t.Fatal("expected frame size above uint16 maximum to fail")
	}
}

func TestEncoderWritesFrames(t *testing.T) {
	stream := buildMixedStream(20)
	var output bytes.Buffer
	encoder := ptpv2.NewEncoder(&output)
	frames := splitPTPFrames(t, stream)
	for _, frame := range frames {
		message, err := ptpv2.DecodeMessage(frame)
		if err != nil {
			t.Fatalf("decode fixture: %v", err)
		}
		if err := encoder.WriteMessage(message); err != nil {
			t.Fatalf("WriteMessage: %v", err)
		}
	}
	if !bytes.Equal(output.Bytes(), stream) {
		t.Fatal("stream encoder output differs from fixture stream")
	}
}
