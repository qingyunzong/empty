package ply

import (
	"bytes"
	"math"
	"testing"
)

func makeVertexData(b testing.TB, vertexCount int) []byte {
	b.Helper()
	header := &Header{
		Format:  FormatBinaryLittleEndian,
		Version: "1.0",
		Elements: []Element{
			{
				Name:  "vertex",
				Count: uint64(vertexCount),
				Properties: []Property{
					{Name: "x", Type: TypeFloat},
					{Name: "y", Type: TypeFloat},
					{Name: "z", Type: TypeFloat},
					{Name: "quality", Type: TypeUChar},
				},
			},
		},
	}

	var buf bytes.Buffer
	enc, err := NewEncoder(&buf, header)
	if err != nil {
		b.Fatal(err)
	}
	for index := 0; index < vertexCount; index++ {
		err := enc.WriteRecord(0,
			uint64(math.Float32bits(float32(index))),
			uint64(math.Float32bits(float32(index)*0.5)),
			uint64(math.Float32bits(float32(index)*-1.25)),
			uint64(index%256),
		)
		if err != nil {
			b.Fatal(err)
		}
	}
	if err := enc.Close(); err != nil {
		b.Fatal(err)
	}
	return buf.Bytes()
}

func BenchmarkDecodeVertices(b *testing.B) {
	const vertexCount = 200000
	data := makeVertexData(b, vertexCount)

	b.SetBytes(int64(len(data)))
	b.ReportAllocs()
	b.ResetTimer()

	var vertexEvents int64
	for iteration := 0; iteration < b.N; iteration++ {
		dec, err := NewDecoder(bytes.NewReader(data))
		if err != nil {
			b.Fatal(err)
		}
		vertexEvents = 0
		for {
			event, err := dec.Next()
			if err != nil {
				break
			}
			if event.ElementIndex == 0 {
				vertexEvents++
			}
		}
		if vertexEvents != int64(vertexCount)*4+2 {
			b.Fatalf("unexpected event count %d", vertexEvents)
		}
	}

	b.ReportMetric(float64(vertexCount)*float64(b.N)/b.Elapsed().Seconds(), "vevents/s")

	if b.Elapsed() > 0 {
		rate := float64(vertexCount) * float64(b.N) / b.Elapsed().Seconds()
		if rate < 110000 {
			b.Fatalf("vertex event rate %.0f/s below required 110000/s", rate)
		}
	}
}

func BenchmarkDecodeFragmentedVertices(b *testing.B) {
	const vertexCount = 200000
	data := makeVertexData(b, vertexCount)

	b.ReportAllocs()
	b.ResetTimer()

	for iteration := 0; iteration < b.N; iteration++ {
		dec, err := NewDecoder(&fragmentReader{data: data, sizes: []int{1, 3, 7}})
		if err != nil {
			b.Fatal(err)
		}
		var seen int64
		for {
			event, err := dec.Next()
			if err != nil {
				break
			}
			if event.ElementIndex == 0 {
				seen++
			}
		}
		if seen != int64(vertexCount)*4+2 {
			b.Fatalf("unexpected event count %d", seen)
		}
	}
}
