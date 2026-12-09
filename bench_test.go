package openvpnframe_test

import (
	"testing"

	ovf "prescreen.local/ps-2bdb1f7495"
)

func benchmarkACKFrame(acks int) []byte {
	ids := make([]uint32, acks)
	for i := range ids {
		ids[i] = uint32(1000 + i)
	}
	return fuzzSeed(ovf.ControlSpec{
		Opcode:        ovf.OpcodeAckV1,
		KeyID:         0,
		LocalSession:  testSID(0x10),
		Sequence:      0x12345678,
		ACKs:          ids,
		RemoteSession: testSID(0xa0),
	})
}

var (
	sinkHeader ovf.Header
	sinkFrame  *ovf.Frame
	sinkU32    uint32
	sinkBytes  []byte
)

// BenchmarkParseHeader is the headline single-core decode metric. It uses the
// zero-allocation path and a realistic 4-entry ACK array.
func BenchmarkParseHeader(b *testing.B) {
	frame := benchmarkACKFrame(4)
	b.SetBytes(int64(len(frame)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		header, err := ovf.ParseHeader(frame)
		if err != nil {
			b.Fatal(err)
		}
		sinkHeader = header
		sinkU32 = header.AckID(2)
	}
	_ = sinkHeader
	_ = sinkU32
}

// BenchmarkParseHeaderMaxACKs measures the 255-entry worst case.
func BenchmarkParseHeaderMaxACKs(b *testing.B) {
	frame := benchmarkACKFrame(255)
	b.SetBytes(int64(len(frame)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		header, err := ovf.ParseHeader(frame)
		if err != nil {
			b.Fatal(err)
		}
		sinkHeader = header
		sinkU32 = header.AckID(254)
	}
	_ = sinkHeader
	_ = sinkU32
}

// BenchmarkDecodeControl measures the full Frame-returning decoder.
func BenchmarkDecodeControl(b *testing.B) {
	frame := benchmarkACKFrame(4)
	b.SetBytes(int64(len(frame)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		decoded, err := ovf.Decode(frame)
		if err != nil {
			b.Fatal(err)
		}
		sinkFrame = decoded
	}
	_ = sinkFrame
}

// BenchmarkDecodeIntoReusedFrame measures the pool-friendly full decode:
// reusing one Frame keeps the hot path at zero heap allocations.
func BenchmarkDecodeIntoReusedFrame(b *testing.B) {
	frame := benchmarkACKFrame(4)
	var decoded ovf.Frame
	b.SetBytes(int64(len(frame)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if err := ovf.DecodeInto(frame, &decoded); err != nil {
			b.Fatal(err)
		}
		sinkU32 = decoded.Sequence
	}
	_ = sinkU32
}

// BenchmarkValidatePipeline measures decode plus auth-tail boundary policy
// without replay state.
func BenchmarkValidatePipeline(b *testing.B) {
	base := benchmarkACKFrame(4)
	frame := append(append([]byte{}, base...), make([]byte, ovf.AuthLenSHA1)...)
	v := &ovf.Validator{AuthTailLength: ovf.AuthLenSHA1}
	b.SetBytes(int64(len(frame)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		decoded, err := v.Validate(frame)
		if err != nil {
			b.Fatal(err)
		}
		sinkFrame = decoded
	}
	_ = sinkFrame
}

// BenchmarkEncodeControl measures frame construction.
func BenchmarkEncodeControl(b *testing.B) {
	spec := ovf.ControlSpec{
		Opcode: ovf.OpcodeControlV1, KeyID: 1, LocalSession: testSID(0x10),
		Sequence: 1, ACKs: []uint32{1, 2, 3, 4}, RemoteSession: testSID(0xa0),
		Message: []byte("control"),
	}
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		encoded, err := ovf.EncodeControl(spec)
		if err != nil {
			b.Fatal(err)
		}
		sinkBytes = encoded
	}
	_ = sinkBytes
}

// BenchmarkReplayWindowAccept measures the mutex-protected bitmap check.
func BenchmarkReplayWindowAccept(b *testing.B) {
	w := ovf.NewReplayWindow(64)
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if !w.Accept(uint32(i)) {
			// With a monotonic counter the window always advances; a reject
			// here would indicate a correctness regression.
			b.Fatalf("unexpected replay rejection at i=%d", i)
		}
	}
}

// BenchmarkParseHeaderParallel exercises the pure decoder across all CPUs.
func BenchmarkParseHeaderParallel(b *testing.B) {
	frame := benchmarkACKFrame(4)
	b.ReportAllocs()
	b.RunParallel(func(pb *testing.PB) {
		var localSink uint32
		for pb.Next() {
			header, err := ovf.ParseHeader(frame)
			if err != nil {
				b.Fatal(err)
			}
			localSink = header.Sequence
		}
		_ = localSink
	})
}
