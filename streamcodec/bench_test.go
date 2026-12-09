package streamcodec

import "testing"

func benchStream(b testing.TB) []byte {
	did, err := ParseDisplayID(buildDisplayID(&testing.T{}))
	if err != nil {
		b.Fatalf("parse: %v", err)
	}
	frames := []Frame{
		{Kind: KindDisplayID, DisplayID: did},
		{Kind: KindSPD, SPD: buildSPD(&testing.T{})},
	}
	var stream []byte
	for i := 0; i < 64; i++ {
		for _, f := range frames {
			stream, err = AppendFrame(stream, f)
			if err != nil {
				b.Fatalf("append: %v", err)
			}
		}
	}
	return stream
}

// BenchmarkStreamDecode measures full pipeline throughput: stream framing,
// DisplayID validation and SPD CRC-16 verification.
func BenchmarkStreamDecode(b *testing.B) {
	stream := benchStream(b)
	d := NewDecoder()
	b.SetBytes(int64(len(stream)))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		d.Write(stream)
		for {
			_, err := d.Next()
			if err == ErrNeedMoreData {
				break
			}
			if err != nil {
				b.Fatalf("decode: %v", err)
			}
		}
	}
}

func BenchmarkParseDisplayID(b *testing.B) {
	raw := buildDisplayID(&testing.T{})
	b.SetBytes(int64(len(raw)))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := ParseDisplayID(raw); err != nil {
			b.Fatalf("parse: %v", err)
		}
	}
}

func BenchmarkParseSPD(b *testing.B) {
	raw := buildSPD(&testing.T{}).Bytes()
	b.SetBytes(int64(len(raw)))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := ParseSPD(raw); err != nil {
			b.Fatalf("parse: %v", err)
		}
	}
}

func BenchmarkEncodeFrame(b *testing.B) {
	did, err := ParseDisplayID(buildDisplayID(&testing.T{}))
	if err != nil {
		b.Fatalf("parse: %v", err)
	}
	f := Frame{Kind: KindDisplayID, DisplayID: did}
	buf := make([]byte, 0, 256)
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		var err error
		buf, err = AppendFrame(buf[:0], f)
		if err != nil {
			b.Fatalf("encode: %v", err)
		}
	}
}
