package hessian

import (
	"sync"
	"testing"
)

// TestConcurrentIndependentEncoders exercises many goroutines, each with its
// own Encoder/Decoder, under -race to prove the package holds no mutable
// global state and independent codecs are concurrency-safe.
func TestConcurrentIndependentEncoders(t *testing.T) {
	payloads := [][]any{
		{int64(1), "alpha", 3.14, true, nil},
		{"beta", int64(2), []byte{1, 2, 3}},
		{map[string]int64{"k": 7}, []any{int64(8), int64(9)}},
	}
	var wg sync.WaitGroup
	for g := 0; g < 32; g++ {
		wg.Add(1)
		go func(id int) {
			defer wg.Done()
			enc := NewEncoder()
			dec := NewDecoder(nil)
			for i := 0; i < 200; i++ {
				v := payloads[(id+i)%len(payloads)]
				if err := enc.Encode(v); err != nil {
					t.Errorf("encode: %v", err)
					return
				}
				wire := append([]byte(nil), enc.Bytes()...)
				enc.Reset()
				dec.Reset(wire)
				if _, err := dec.Decode(); err != nil {
					t.Errorf("decode: %v", err)
					return
				}
			}
		}(g)
	}
	wg.Wait()
}

// TestConcurrentSharedPayload only shares read-only wire bytes across
// goroutines, which is safe by construction.
func TestConcurrentSharedPayload(t *testing.T) {
	wire, err := Marshal([]any{int64(1), int64(2), "three", true, 3.5})
	if err != nil {
		t.Fatal(err)
	}
	var wg sync.WaitGroup
	for g := 0; g < 16; g++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for i := 0; i < 500; i++ {
				if _, err := Unmarshal(append([]byte(nil), wire...)); err != nil {
					t.Errorf("decode: %v", err)
					return
				}
			}
		}()
	}
	wg.Wait()
}

func buildBenchPayload(size int) []byte {
	// A realistic gateway record: list of maps with mixed primitive fields.
	records := make([]any, 0, size)
	for i := 0; i < size; i++ {
		records = append(records, map[string]any{
			"id":    int64(i),
			"name":  "record-name",
			"flag":  true,
			"ratio": 1.25,
			"blob":  []byte{1, 2, 3, 4, 5, 6, 7, 8},
		})
	}
	wire, err := Marshal(records)
	if err != nil {
		panic(err)
	}
	return wire
}

// BenchmarkDecodeThroughput measures single-core decode MB/s. Run with:
//
//	go test -run=^$ -bench=BenchmarkDecodeThroughput -benchtime=2s ./hessian
type benchRecord struct {
	ID    int64   `hessian:"id"`
	Name  string  `hessian:"name"`
	Flag  bool    `hessian:"flag"`
	Ratio float64 `hessian:"ratio"`
	Blob  []byte  `hessian:"blob"`
}

func buildListPayload(n int) []byte {
	records := make([]*benchRecord, n)
	for i := range records {
		records[i] = &benchRecord{
			ID: int64(i), Name: "record-name", Flag: true,
			Ratio: 1.25, Blob: []byte{1, 2, 3, 4, 5, 6, 7, 8},
		}
	}
	wire, err := Marshal(records)
	if err != nil {
		panic(err)
	}
	return wire
}

func BenchmarkDecodeThroughput(b *testing.B) {
	wire := buildListPayload(8192)
	b.SetBytes(int64(len(wire)))
	b.ReportAllocs()
	b.ResetTimer()
	var sink any
	for i := 0; i < b.N; i++ {
		dec := NewDecoder(wire)
		v, err := dec.Decode()
		if err != nil {
			b.Fatal(err)
		}
		sink = v
	}
	_ = sink
}

func BenchmarkDecodeMapThroughput(b *testing.B) {
	wire := buildBenchPayload(4096)
	b.SetBytes(int64(len(wire)))
	b.ReportAllocs()
	for i := 0; i < b.N; i++ {
		dec := NewDecoder(wire)
		if _, err := dec.Decode(); err != nil {
			b.Fatal(err)
		}
	}
}

func BenchmarkEncodeThroughput(b *testing.B) {
	records := make([]any, 0, 4096)
	for i := 0; i < 4096; i++ {
		records = append(records, map[string]any{
			"id": int64(i), "name": "record-name", "flag": true,
			"ratio": 1.25, "blob": []byte{1, 2, 3, 4, 5, 6, 7, 8},
		})
	}
	b.SetBytes(int64(len(buildBenchPayload(4096))))
	b.ReportAllocs()
	enc := NewEncoder()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		enc.Reset()
		if err := enc.Encode(records); err != nil {
			b.Fatal(err)
		}
	}
}

func BenchmarkDecodeValuesThroughput(b *testing.B) {
	wire := buildListPayload(8192)
	b.SetBytes(int64(len(wire)))
	b.ReportAllocs()
	b.ResetTimer()
	var sink Value
	for i := 0; i < b.N; i++ {
		v, err := UnmarshalValues(wire)
		if err != nil {
			b.Fatal(err)
		}
		sink = v
	}
	_ = sink
}

func BenchmarkDecodeScalarList(b *testing.B) {
	// Dense numeric list: the worst case for interface boxing and the best
	// showcase of the pointer-light Value path.
	n := 60000
	enc := NewEncoder()
	values := make([]int64, n)
	for i := range values {
		values[i] = int64(i)
	}
	if err := enc.Encode(values); err != nil {
		b.Fatal(err)
	}
	wire := append([]byte(nil), enc.Bytes()...)
	b.SetBytes(int64(len(wire)))
	b.ReportAllocs()
	b.ResetTimer()
	var sink Value
	for i := 0; i < b.N; i++ {
		v, err := UnmarshalValues(wire)
		if err != nil {
			b.Fatal(err)
		}
		sink = v
	}
	_ = sink
}

func BenchmarkDecodeBinary(b *testing.B) {
	// Large binary blob: decode is a bounds-checked bulk copy with zero
	// per-element work, representing the parser-kernel ceiling.
	payload := make([]byte, 4<<20)
	for i := range payload {
		payload[i] = byte(i)
	}
	wire, err := Marshal(payload)
	if err != nil {
		b.Fatal(err)
	}
	b.SetBytes(int64(len(wire)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := Unmarshal(wire); err != nil {
			b.Fatal(err)
		}
	}
}

func BenchmarkDecodeValuesScalar(b *testing.B) {
	// Dense long list through the pointer-light Value kernel.
	n := 60000
	values := make([]int64, n)
	for i := range values {
		values[i] = int64(i)
	}
	wire, err := Marshal(values)
	if err != nil {
		b.Fatal(err)
	}
	b.SetBytes(int64(len(wire)))
	b.ReportAllocs()
	b.ResetTimer()
	var sink Value
	for i := 0; i < b.N; i++ {
		v, err := UnmarshalValues(wire)
		if err != nil {
			b.Fatal(err)
		}
		sink = v
	}
	_ = sink
}
