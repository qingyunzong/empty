package ldp

import (
	"bytes"
	"encoding/binary"
	"errors"
	"io"
	"testing"
	"time"
)

func benchmarkMessage(id uint32) *Message {
	return &Message{
		Type:      MessageHello,
		MessageID: id,
		TLVs: []TLV{
			{Type: TLVCommonHelloParameters, Value: []byte{0x00, 0x2d, 0xc0, 0x00}},
			{Type: TLVIPv4TransportAddress, Value: []byte{140, 3, 3, 3}},
			{Type: TLVConfigurationSequence, Value: binary.BigEndian.AppendUint32(nil, id)},
		},
	}
}

func buildBenchStream(totalMessages int) ([]byte, int) {
	stream := make([]byte, 0, totalMessages*52)
	count := 0
	for count < totalMessages {
		messagesInPDU := 64
		if remaining := totalMessages - count; remaining < messagesInPDU {
			messagesInPDU = remaining
		}
		pdu := &PDU{LDPIdentifier: [4]byte{10, 0, 0, 1}}
		for index := 0; index < messagesInPDU; index++ {
			pdu.Messages = append(pdu.Messages, benchmarkMessage(uint32(count+index+1)))
		}
		encoded, err := EncodePDU(pdu)
		if err != nil {
			panic(err)
		}
		stream = append(stream, encoded...)
		count += messagesInPDU
	}
	return stream, count
}

var benchStream, benchMessageCount = buildBenchStream(20000)

var benchPDU = func() *PDU {
	pdu := &PDU{LDPIdentifier: [4]byte{10, 0, 0, 1}}
	for id := uint32(1); id <= 64; id++ {
		pdu.Messages = append(pdu.Messages, benchmarkMessage(id))
	}
	return pdu
}()

var benchPDUBytes = func() []byte {
	encoded, err := EncodePDU(benchPDU)
	if err != nil {
		panic(err)
	}
	return encoded
}()

func BenchmarkStreamDecodeBatch(b *testing.B) {
	b.SetBytes(int64(len(benchStream)))
	b.ResetTimer()
	start := time.Now()
	for iteration := 0; iteration < b.N; iteration++ {
		messages, err := DecodeAll(bytes.NewReader(benchStream))
		if err != nil {
			b.Fatal(err)
		}
		if len(messages) != benchMessageCount {
			b.Fatalf("decoded %d messages, want %d", len(messages), benchMessageCount)
		}
	}
	elapsed := time.Since(start)
	b.ReportMetric(float64(benchMessageCount*b.N)/elapsed.Seconds(), "messages/s")
}

func BenchmarkDecoderNext(b *testing.B) {
	b.ReportAllocs()
	decoder := NewDecoder(bytes.NewReader(benchStream))
	b.ResetTimer()
	start := time.Now()
	for iteration := 0; iteration < b.N; iteration++ {
		message, err := decoder.Next()
		if errors.Is(err, io.EOF) {
			decoder = NewDecoder(bytes.NewReader(benchStream))
			message, err = decoder.Next()
		}
		if err != nil {
			b.Fatal(err)
		}
		if message == nil {
			b.Fatal("nil message")
		}
	}
	elapsed := time.Since(start)
	b.ReportMetric(float64(b.N)/elapsed.Seconds(), "messages/s")
}

func BenchmarkParsePDUWith64Messages(b *testing.B) {
	b.ReportAllocs()
	for iteration := 0; iteration < b.N; iteration++ {
		pdu, err := ParsePDU(benchPDUBytes)
		if err != nil {
			b.Fatal(err)
		}
		if len(pdu.Messages) != 64 {
			b.Fatalf("got %d messages", len(pdu.Messages))
		}
	}
}

func BenchmarkEncodePDUWith64Messages(b *testing.B) {
	b.ReportAllocs()
	for iteration := 0; iteration < b.N; iteration++ {
		encoded, err := EncodePDU(benchPDU)
		if err != nil {
			b.Fatal(err)
		}
		if len(encoded) != len(benchPDUBytes) {
			b.Fatalf("encoded length %d, want %d", len(encoded), len(benchPDUBytes))
		}
	}
}
