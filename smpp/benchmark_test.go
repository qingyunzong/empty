package smpp_test

import (
	"testing"

	"prescreen.local/ps-5199108a7a/smpp"
)

func mustEncodeBenchmarkMessage(message *smpp.Message, sequence uint32) []byte {
	frame, err := smpp.EncodeMessage(message, sequence)
	if err != nil {
		panic(err)
	}
	return frame
}

var benchmarkFrame = mustEncodeBenchmarkMessage(sampleMessage(smpp.CommandSubmitSM), 1)
var benchmarkSink *smpp.PDU
var benchmarkBytes []byte

type repeatingFrameReader struct {
	frame []byte
	pos   int
}

func (r *repeatingFrameReader) Read(p []byte) (int, error) {
	if r.pos >= len(r.frame) {
		r.pos = 0
	}
	n := copy(p, r.frame[r.pos:])
	r.pos += n
	return n, nil
}

type repeatingOneByteReader struct {
	frame []byte
	pos   int
}

func (r *repeatingOneByteReader) Read(p []byte) (int, error) {
	if r.pos >= len(r.frame) {
		r.pos = 0
	}
	p[0] = r.frame[r.pos]
	r.pos++
	return 1, nil
}

func BenchmarkDecodeSubmitSM(b *testing.B) {
	frame := benchmarkFrame
	b.SetBytes(int64(len(frame)))
	b.ReportAllocs()

	var sink *smpp.PDU
	for i := 0; i < b.N; i++ {
		pdu, err := smpp.DecodePDU(frame)
		if err != nil {
			b.Fatal(err)
		}
		sink = pdu
	}
	benchmarkSink = sink
}

func BenchmarkDecodeDeliverSM(b *testing.B) {
	frame := mustEncodeBenchmarkMessage(sampleMessage(smpp.CommandDeliverSM), 1)
	b.SetBytes(int64(len(frame)))
	b.ReportAllocs()

	var sink *smpp.PDU
	for i := 0; i < b.N; i++ {
		pdu, err := smpp.DecodePDU(frame)
		if err != nil {
			b.Fatal(err)
		}
		sink = pdu
	}
	benchmarkSink = sink
}

func BenchmarkDecoderReadPDU(b *testing.B) {
	reader := &repeatingFrameReader{frame: benchmarkFrame}
	decoder := smpp.NewDecoder(reader)
	b.SetBytes(int64(len(benchmarkFrame)))
	b.ReportAllocs()

	var sink *smpp.PDU
	for i := 0; i < b.N; i++ {
		pdu, err := decoder.ReadPDU()
		if err != nil {
			b.Fatal(err)
		}
		sink = pdu
	}
	benchmarkSink = sink
}

func BenchmarkDecoderOneByteReader(b *testing.B) {
	reader := &repeatingOneByteReader{frame: benchmarkFrame}
	decoder := smpp.NewDecoder(reader)
	b.SetBytes(int64(len(benchmarkFrame)))
	b.ReportAllocs()

	var sink *smpp.PDU
	for i := 0; i < b.N; i++ {
		pdu, err := decoder.ReadPDU()
		if err != nil {
			b.Fatal(err)
		}
		sink = pdu
	}
	benchmarkSink = sink
}

func BenchmarkEncodeSubmitSM(b *testing.B) {
	message := sampleMessage(smpp.CommandSubmitSM)
	b.SetBytes(int64(len(benchmarkFrame)))
	b.ReportAllocs()

	var sink []byte
	for i := 0; i < b.N; i++ {
		frame, err := smpp.EncodeMessage(message, 1)
		if err != nil {
			b.Fatal(err)
		}
		sink = frame
	}
	benchmarkBytes = sink
}

func BenchmarkIncrementalBytePush(b *testing.B) {
	stream := benchmarkFrame
	b.SetBytes(int64(len(stream)))
	b.ReportAllocs()

	var last *smpp.PDU
	for i := 0; i < b.N; i++ {
		decoder := smpp.NewIncrementalDecoder()
		var pdus []*smpp.PDU
		for offset := 0; offset < len(stream); offset++ {
			next, err := decoder.Push(stream[offset : offset+1])
			if err != nil {
				b.Fatal(err)
			}
			pdus = append(pdus, next...)
		}
		if len(pdus) != 1 {
			b.Fatalf("got %d PDUs", len(pdus))
		}
		last = pdus[0]
	}
	benchmarkSink = last
}
