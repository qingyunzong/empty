package tracebatch

import "testing"

func encodeMillionAttributeStream(b *testing.B) []byte {
	b.Helper()
	options := DefaultOptions()
	attributes := []Attribute{{Key: "k", Value: Value{Type: ValueString, String: "v"}}}
	data := appendBatchHeader(nil, millionSpanCount)
	for index := uint64(1); index <= millionSpanCount; index++ {
		span := Span{
			TraceID:      TraceID{0x54, 0x52, 0x42, 0x31, byte(index >> 56), byte(index >> 48), byte(index >> 40), byte(index >> 32), byte(index >> 24), byte(index >> 16), byte(index >> 8), byte(index)},
			SpanID:       SpanID(index),
			ParentSpanID: SpanID(index - 1),
			StartTime:    index,
			EndTime:      index + 1,
			Name:         "span",
			Attributes:   attributes,
		}
		var err error
		data, err = appendSpan(data, &span, options, int(index-1))
		if err != nil {
			b.Fatalf("append span %d: %v", index, err)
		}
	}
	return data
}

func BenchmarkDecodeMillionSpansWithAttributes(b *testing.B) {
	data := encodeMillionAttributeStream(b)
	b.ReportAllocs()
	b.SetBytes(int64(len(data)))
	b.ResetTimer()
	for iteration := 0; iteration < b.N; iteration++ {
		batch, err := Decode(data)
		if err != nil {
			b.Fatal(err)
		}
		if len(batch.Spans) != millionSpanCount {
			b.Fatalf("decoded %d spans", len(batch.Spans))
		}
	}
}
