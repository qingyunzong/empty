package modbustcp

import "testing"

func BenchmarkSplitADU(b *testing.B) {
	frame := []byte{0x12, 0x34, 0, 0, 0, 6, 1, FunctionReadHoldingRegisters, 0, 0, 0, 2}
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		adu, _, err := SplitADU(frame)
		if err != nil || len(adu) != len(frame) {
			b.Fatalf("SplitADU failed: adu=%x err=%v", adu, err)
		}
	}
}

func BenchmarkFramerFeed(b *testing.B) {
	frame, err := MarshalADU(0x1234, 1, []byte{FunctionReadHoldingRegisters, 0, 0, 0, 2})
	if err != nil {
		b.Fatal(err)
	}
	stream := make([]byte, 0, len(frame)*4096)
	for i := 0; i < 4096; i++ {
		stream = append(stream, frame...)
	}

	b.ReportAllocs()
	b.SetBytes(int64(len(stream)))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		framer := NewFramer()
		frames, err := framer.Feed(stream)
		if err != nil {
			b.Fatal(err)
		}
		if len(frames) != 4096 {
			b.Fatalf("got %d frames", len(frames))
		}
	}
}

func BenchmarkUnmarshalPDU(b *testing.B) {
	pdu, err := MarshalRequest(WriteMultipleRegistersRequest{Address: 10, Values: []uint16{1, 2, 3, 4}})
	if err != nil {
		b.Fatal(err)
	}
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := UnmarshalPDU(pdu, Request); err != nil {
			b.Fatal(err)
		}
	}
}
