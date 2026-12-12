package tracebatch

import (
	"bytes"
	"encoding/binary"
	"errors"
	"io"
	"math"
	"math/rand"
	"reflect"
	"strings"
	"testing"
)

type chunkReader struct {
	data  []byte
	pos   int
	chunk int
}

func (r *chunkReader) Read(p []byte) (int, error) {
	if r.pos >= len(r.data) {
		return 0, io.EOF
	}
	if len(p) == 0 {
		return 0, nil
	}
	n := r.chunk
	if n <= 0 || n > len(p) {
		n = len(p)
	}
	if remaining := len(r.data) - r.pos; n > remaining {
		n = remaining
	}
	copy(p[:n], r.data[r.pos:r.pos+n])
	r.pos += n
	return n, nil
}

func richBatch() *Batch {
	return &Batch{Spans: []Span{
		{
			TraceID:      TraceID{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f},
			SpanID:       1001,
			ParentSpanID: 0,
			StartTime:    1_700_000_000_000_000_000,
			EndTime:      1_700_000_000_000_001_234,
			Name:         "root span",
			Attributes: []Attribute{
				{Key: "service.name", Value: Value{Type: ValueString, String: "collector"}},
				{Key: "empty.string", Value: Value{Type: ValueString, String: ""}},
				{Key: "retry.count", Value: Value{Type: ValueInt64, Int64: -42}},
				{Key: "ratio", Value: Value{Type: ValueFloat64, Float64: 0.375}},
				{Key: "enabled", Value: Value{Type: ValueBool, Bool: true}},
				{Key: "disabled", Value: Value{Type: ValueBool, Bool: false}},
				{Key: "payload", Value: Value{Type: ValueBytes, Bytes: []byte{0x00, 0x01, 0x02, 0xff}}},
			},
		},
		{
			TraceID:      TraceID{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f},
			SpanID:       1002,
			ParentSpanID: 1001,
			StartTime:    1_700_000_000_000_001_000,
			EndTime:      1_700_000_000_000_002_000,
			Name:         "子操作 / üñïcode",
			Attributes: []Attribute{
				{Key: "db.statement", Value: Value{Type: ValueString, String: "SELECT 1"}},
				{Key: "temperature", Value: Value{Type: ValueFloat64, Float64: -2.5}},
			},
		},
		{
			TraceID:      TraceID{0xff, 0xfe, 0xfd, 0xfc, 0xfb, 0xfa, 0xf9, 0xf8, 0xf7, 0xf6, 0xf5, 0xf4, 0xf3, 0xf2, 0xf1, 0xf0},
			SpanID:       1003,
			ParentSpanID: 1002,
			StartTime:    123,
			EndTime:      456,
			Name:         "",
			Attributes:   nil,
		},
	}}
}

func TestRoundTripAndCanonicalReencode(t *testing.T) {
	batch := richBatch()
	encoded, err := Encode(batch)
	if err != nil {
		t.Fatalf("Encode: %v", err)
	}
	if len(encoded) != batchHeaderSize+spanHeaderSize+len("root span")+
		attributeWireSize(batch.Spans[0].Attributes)+
		spanHeaderSize+len("子操作 / üñïcode")+attributeWireSize(batch.Spans[1].Attributes)+
		spanHeaderSize {
		t.Fatalf("encoded length = %d", len(encoded))
	}

	decoded, err := Decode(encoded)
	if err != nil {
		t.Fatalf("Decode: %v", err)
	}
	if !reflect.DeepEqual(decoded, batch) {
		t.Fatalf("decoded batch mismatch\nwant: %#v\ngot:  %#v", batch, decoded)
	}

	reencoded, err := Encode(decoded)
	if err != nil {
		t.Fatalf("re-encode: %v", err)
	}
	if !bytes.Equal(encoded, reencoded) {
		t.Fatalf("canonical re-encoding is not byte-identical")
	}

	var buffered bytes.Buffer
	if err := EncodeTo(&buffered, batch); err != nil {
		t.Fatalf("EncodeTo: %v", err)
	}
	if !bytes.Equal(buffered.Bytes(), encoded) {
		t.Fatalf("EncodeTo output differs from Encode")
	}

	encoder := NewEncoder(&bytes.Buffer{})
	if err := encoder.EncodeBatch(batch); err != nil {
		t.Fatalf("Encoder.EncodeBatch: %v", err)
	}
}

func attributeWireSize(attributes []Attribute) int {
	size := 0
	for _, attribute := range attributes {
		size += 4 + len(attribute.Key) + 1
		switch attribute.Value.Type {
		case ValueString:
			size += 4 + len(attribute.Value.String)
		case ValueBytes:
			size += 4 + len(attribute.Value.Bytes)
		case ValueInt64, ValueFloat64:
			size += 8
		case ValueBool:
			size++
		}
	}
	return size
}

func TestArbitraryChunkingEquivalence(t *testing.T) {
	batch := richBatch()
	encoded, err := Encode(batch)
	if err != nil {
		t.Fatal(err)
	}
	want, err := Decode(encoded)
	if err != nil {
		t.Fatal(err)
	}

	chunkSizes := []int{1, 2, 3, 4, 5, 7, 8, 13, 16, 31, 64, 128, 1024}
	for _, chunkSize := range chunkSizes {
		reader := &chunkReader{data: encoded, chunk: chunkSize}
		got, err := DecodeBatch(reader)
		if err != nil {
			t.Fatalf("chunk size %d: DecodeBatch: %v", chunkSize, err)
		}
		if !reflect.DeepEqual(got, want) {
			t.Fatalf("chunk size %d produced different batch", chunkSize)
		}
		if reader.pos != len(encoded) {
			t.Fatalf("chunk size %d consumed %d/%d", chunkSize, reader.pos, len(encoded))
		}
	}

	var streamed []Span
	stats, err := StreamSpans(&chunkReader{data: encoded, chunk: 1}, func(span Span) error {
		streamed = append(streamed, span)
		return nil
	})
	if err != nil {
		t.Fatalf("StreamSpans one byte at a time: %v", err)
	}
	if !reflect.DeepEqual(streamed, want.Spans) {
		t.Fatal("StreamSpans output differs from block decode")
	}
	if stats.Spans != uint64(len(batch.Spans)) || stats.Batches != 1 {
		t.Fatalf("unexpected stats: %+v", stats)
	}
	if stats.BytesRead != int64(len(encoded)) {
		t.Fatalf("stats bytes = %d, want %d", stats.BytesRead, len(encoded))
	}

	twoBatches := append(append([]byte{}, encoded...), encoded...)
	all, err := DecodeAll(&chunkReader{data: twoBatches, chunk: 17})
	if err != nil {
		t.Fatalf("DecodeAll chunked: %v", err)
	}
	if len(all) != 2 || !reflect.DeepEqual(all[0], want) || !reflect.DeepEqual(all[1], want) {
		t.Fatalf("DecodeAll returned %d batches", len(all))
	}
	if _, err := Decode(twoBatches); !errors.Is(err, ErrTrailingData) {
		t.Fatalf("Decode concatenated batches error = %v, want ErrTrailingData", err)
	}
}

func TestEveryPrefixIsTruncated(t *testing.T) {
	encoded, err := Encode(richBatch())
	if err != nil {
		t.Fatal(err)
	}
	for length := 0; length < len(encoded); length++ {
		prefix := encoded[:length]
		_, err := Decode(prefix)
		if !errors.Is(err, ErrTruncated) {
			t.Fatalf("block prefix length %d: error = %v, want ErrTruncated", length, err)
		}
		var decodeError *DecodeError
		if !errors.As(err, &decodeError) || decodeError.Code != CodeTruncated {
			t.Fatalf("prefix length %d: error is not classified truncation: %v", length, err)
		}

		_, err = DecodeBatch(&chunkReader{data: prefix, chunk: 1})
		if !errors.Is(err, ErrTruncated) {
			t.Fatalf("byte-stream prefix length %d: error = %v, want ErrTruncated", length, err)
		}
	}
}

func TestMalformedHeadersAndLengths(t *testing.T) {
	tests := []struct {
		name string
		data []byte
		want error
		code ErrorCode
		opts []Option
	}{
		{
			name: "bad magic",
			data: []byte{'X', 'R', 'B', '1', 1, 0, 0, 0, 0, 0},
			want: ErrInvalidMagic,
			code: CodeInvalidMagic,
		},
		{
			name: "unsupported version",
			data: []byte{'T', 'R', 'B', '1', 2, 0, 0, 0, 0, 0},
			want: ErrUnsupportedVersion,
			code: CodeUnsupportedVersion,
		},
		{
			name: "reserved flags",
			data: []byte{'T', 'R', 'B', '1', 1, 9, 0, 0, 0, 0},
			want: ErrInvalidFlags,
			code: CodeInvalidFlags,
		},
		{
			name: "count over limit",
			data: testBatchHeader(3),
			want: ErrSpanCountTooLarge,
			code: CodeSpanCountTooLarge,
			opts: []Option{WithMaxSpans(2)},
		},
		{
			name: "huge name length",
			data: rawSpanStream(func(header []byte) {
				binary.LittleEndian.PutUint32(header[48:52], math.MaxUint32)
			}, nil),
			want: ErrFieldTooLong,
			code: CodeFieldTooLong,
		},
		{
			name: "huge key length",
			data: rawSpanStream(func(header []byte) {
				binary.LittleEndian.PutUint32(header[52:56], 1)
			}, func(buffer *bytes.Buffer) {
				putU32(buffer, math.MaxUint32)
			}),
			want: ErrFieldTooLong,
			code: CodeFieldTooLong,
		},
		{
			name: "huge string value length",
			data: rawSpanStream(func(header []byte) {
				binary.LittleEndian.PutUint32(header[52:56], 1)
			}, func(buffer *bytes.Buffer) {
				putU32(buffer, 1)
				buffer.WriteByte('k')
				buffer.WriteByte(byte(ValueString))
				putU32(buffer, math.MaxUint32)
			}),
			want: ErrFieldTooLong,
			code: CodeFieldTooLong,
		},
		{
			name: "attribute count over limit",
			data: rawSpanStream(func(header []byte) {
				binary.LittleEndian.PutUint32(header[52:56], math.MaxUint32)
			}, nil),
			want: ErrAttributeCountLarge,
			code: CodeAttributeCountLarge,
		},
		{
			name: "unknown value type",
			data: rawSpanStream(func(header []byte) {
				binary.LittleEndian.PutUint32(header[52:56], 1)
			}, func(buffer *bytes.Buffer) {
				putU32(buffer, 1)
				buffer.WriteByte('k')
				buffer.WriteByte(9)
			}),
			want: ErrInvalidEncoding,
			code: CodeInvalidEncoding,
		},
		{
			name: "invalid boolean",
			data: rawSpanStream(func(header []byte) {
				binary.LittleEndian.PutUint32(header[52:56], 1)
			}, func(buffer *bytes.Buffer) {
				putU32(buffer, 1)
				buffer.WriteByte('k')
				buffer.WriteByte(byte(ValueBool))
				buffer.WriteByte(2)
			}),
			want: ErrInvalidEncoding,
			code: CodeInvalidEncoding,
		},
		{
			name: "invalid utf8 name",
			data: rawSpanStream(func(header []byte) {
				binary.LittleEndian.PutUint32(header[48:52], 1)
			}, func(buffer *bytes.Buffer) {
				buffer.WriteByte(0xff)
			}),
			want: ErrInvalidEncoding,
			code: CodeInvalidEncoding,
		},
	}

	for _, test := range tests {
		t.Run(test.name, func(t *testing.T) {
			_, err := Decode(test.data, test.opts...)
			if !errors.Is(err, test.want) {
				t.Fatalf("Decode error = %v, want %v", err, test.want)
			}
			var decodeError *DecodeError
			if !errors.As(err, &decodeError) || decodeError.Code != test.code {
				t.Fatalf("error %v does not classify as %s", err, test.code)
			}

			_, err = DecodeBatch(&chunkReader{data: test.data, chunk: 1}, test.opts...)
			if !errors.Is(err, test.want) {
				t.Fatalf("chunked DecodeBatch error = %v, want %v", err, test.want)
			}
		})
	}
}

func rawSpanStream(mutateHeader func([]byte), appendBody func(*bytes.Buffer)) []byte {
	batchHeader := batchHeaderBytes(1)
	data := append([]byte{}, batchHeader[:]...)
	var spanHeader [spanHeaderSize]byte
	binary.LittleEndian.PutUint64(spanHeader[16:24], 1)
	binary.LittleEndian.PutUint64(spanHeader[24:32], 0)
	binary.LittleEndian.PutUint64(spanHeader[32:40], 1)
	binary.LittleEndian.PutUint64(spanHeader[40:48], 2)
	if mutateHeader != nil {
		mutateHeader(spanHeader[:])
	}
	data = append(data, spanHeader[:]...)
	if appendBody != nil {
		var body bytes.Buffer
		appendBody(&body)
		data = append(data, body.Bytes()...)
	}
	return data
}

func putU32(buffer *bytes.Buffer, value uint32) {
	var encoded [4]byte
	binary.LittleEndian.PutUint32(encoded[:], value)
	buffer.Write(encoded[:])
}

func testBatchHeader(count uint32) []byte {
	header := batchHeaderBytes(count)
	return append([]byte(nil), header[:]...)
}

func TestDuplicateSpanIDConflict(t *testing.T) {
	batch := &Batch{Spans: []Span{
		{SpanID: 7, StartTime: 1, EndTime: 2, Name: "first"},
		{SpanID: 7, StartTime: 3, EndTime: 4, Name: "second"},
	}}
	data, err := Encode(batch)
	if err != nil {
		t.Fatal(err)
	}

	_, err = Decode(data)
	if !errors.Is(err, ErrDuplicateSpanID) {
		t.Fatalf("Decode duplicate error = %v", err)
	}
	if err := ValidateBatch(batch); !errors.Is(err, ErrDuplicateSpanID) {
		t.Fatalf("ValidateBatch duplicate error = %v", err)
	}

	var emitted int
	_, err = StreamSpans(bytes.NewReader(data), func(Span) error {
		emitted++
		return nil
	})
	if !errors.Is(err, ErrDuplicateSpanID) {
		t.Fatalf("StreamSpans duplicate error = %v", err)
	}

	decoded, err := Decode(data, WithSemanticValidation(false))
	if err != nil {
		t.Fatalf("validation disabled should parse duplicates: %v", err)
	}
	if len(decoded.Spans) != 2 {
		t.Fatalf("decoded spans = %d", len(decoded.Spans))
	}
}

func TestParentCyclesAndValidGraphs(t *testing.T) {
	tests := []struct {
		name  string
		spans []Span
		cycle bool
	}{
		{name: "self loop", spans: []Span{{SpanID: 1, ParentSpanID: 1, StartTime: 0, EndTime: 1}}, cycle: true},
		{name: "two cycle reverse order", spans: []Span{
			{SpanID: 1, ParentSpanID: 2, StartTime: 0, EndTime: 1},
			{SpanID: 2, ParentSpanID: 1, StartTime: 0, EndTime: 1},
		}, cycle: true},
		{name: "three cycle", spans: []Span{
			{SpanID: 1, ParentSpanID: 3, StartTime: 0, EndTime: 1},
			{SpanID: 2, ParentSpanID: 1, StartTime: 0, EndTime: 1},
			{SpanID: 3, ParentSpanID: 2, StartTime: 0, EndTime: 1},
		}, cycle: true},
		{name: "forward reference cycle", spans: []Span{
			{SpanID: 1, ParentSpanID: 999, StartTime: 0, EndTime: 1},
			{SpanID: 2, ParentSpanID: 1, StartTime: 0, EndTime: 1},
			{SpanID: 999, ParentSpanID: 2, StartTime: 0, EndTime: 1},
		}, cycle: true},
		{name: "acyclic chain", spans: []Span{
			{SpanID: 1, ParentSpanID: 0, StartTime: 0, EndTime: 1},
			{SpanID: 2, ParentSpanID: 1, StartTime: 1, EndTime: 2},
			{SpanID: 3, ParentSpanID: 2, StartTime: 2, EndTime: 3},
		}, cycle: false},
		{name: "external parent is allowed", spans: []Span{
			{SpanID: 1, ParentSpanID: 987654321, StartTime: 0, EndTime: 1},
			{SpanID: 2, ParentSpanID: 1, StartTime: 1, EndTime: 2},
		}, cycle: false},
		{name: "multiple children", spans: []Span{
			{SpanID: 1, ParentSpanID: 0, StartTime: 0, EndTime: 1},
			{SpanID: 2, ParentSpanID: 1, StartTime: 0, EndTime: 1},
			{SpanID: 3, ParentSpanID: 1, StartTime: 0, EndTime: 1},
			{SpanID: 4, ParentSpanID: 2, StartTime: 0, EndTime: 1},
		}, cycle: false},
	}

	for _, test := range tests {
		t.Run(test.name, func(t *testing.T) {
			batch := &Batch{Spans: test.spans}
			data, err := Encode(batch)
			if err != nil {
				t.Fatal(err)
			}
			err = ValidateBatch(batch)
			if test.cycle && !errors.Is(err, ErrParentCycle) {
				t.Fatalf("ValidateBatch error = %v, want cycle", err)
			}
			if !test.cycle && err != nil {
				t.Fatalf("ValidateBatch unexpectedly failed: %v", err)
			}

			_, err = Decode(data)
			if test.cycle && !errors.Is(err, ErrParentCycle) {
				t.Fatalf("Decode error = %v, want cycle", err)
			}
			if !test.cycle && err != nil {
				t.Fatalf("Decode unexpectedly failed: %v", err)
			}

			_, err = StreamSpans(bytes.NewReader(data), func(Span) error { return nil })
			if test.cycle && !errors.Is(err, ErrParentCycle) {
				t.Fatalf("StreamSpans error = %v, want cycle", err)
			}
			if !test.cycle && err != nil {
				t.Fatalf("StreamSpans unexpectedly failed: %v", err)
			}
		})
	}
}

func TestTimestampInversion(t *testing.T) {
	bad := &Batch{Spans: []Span{{SpanID: 1, StartTime: 100, EndTime: 99}}}
	data, err := Encode(bad)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := Decode(data); !errors.Is(err, ErrTimestampInversion) {
		t.Fatalf("Decode error = %v", err)
	}
	if err := ValidateBatch(bad); !errors.Is(err, ErrTimestampInversion) {
		t.Fatalf("ValidateBatch error = %v", err)
	}

	equal := &Batch{Spans: []Span{{SpanID: 1, StartTime: 100, EndTime: 100}}}
	data, err = Encode(equal)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := Decode(data); err != nil {
		t.Fatalf("equal timestamps should be valid: %v", err)
	}
}

func TestConfiguredLengthLimits(t *testing.T) {
	if _, err := Encode(&Batch{Spans: []Span{{Name: "bad\xffutf8"}}}); !errors.Is(err, ErrInvalidEncoding) {
		t.Fatalf("Encode invalid UTF-8 error = %v", err)
	}

	longName := &Batch{Spans: []Span{{Name: strings.Repeat("n", 100)}}}
	if _, err := Encode(longName, WithMaxNameLength(10)); !errors.Is(err, ErrFieldTooLong) {
		t.Fatalf("encoder limit error = %v", err)
	}

	longKey := &Batch{Spans: []Span{{Attributes: []Attribute{{
		Key:   strings.Repeat("k", 100),
		Value: Value{Type: ValueString, String: "v"},
	}}}}}
	data, err := Encode(longKey, WithMaxAttributeKeyLength(1000))
	if err != nil {
		t.Fatal(err)
	}
	if _, err := Decode(data, WithMaxAttributeKeyLength(10)); !errors.Is(err, ErrFieldTooLong) {
		t.Fatalf("decoder key limit error = %v", err)
	}

	longValue := &Batch{Spans: []Span{{Attributes: []Attribute{{
		Key:   "k",
		Value: Value{Type: ValueBytes, Bytes: bytes.Repeat([]byte{1}, 100)},
	}}}}}
	data, err = Encode(longValue, WithMaxAttributeValueLength(1000))
	if err != nil {
		t.Fatal(err)
	}
	if _, err := Decode(data, WithMaxAttributeValueLength(10)); !errors.Is(err, ErrFieldTooLong) {
		t.Fatalf("decoder value limit error = %v", err)
	}
}

func TestStreamCallbackStop(t *testing.T) {
	data, err := Encode(richBatch())
	if err != nil {
		t.Fatal(err)
	}
	calls := 0
	stats, err := StreamSpans(bytes.NewReader(data), func(Span) error {
		calls++
		if calls == 2 {
			return ErrStop
		}
		return nil
	})
	if err != nil {
		t.Fatalf("StreamSpans stop: %v", err)
	}
	if calls != 2 || stats.Spans != 2 {
		t.Fatalf("calls=%d stats=%+v", calls, stats)
	}
}

func TestRandomBytesNeverPanic(t *testing.T) {
	random := rand.New(rand.NewSource(0x4dc6edbc18))
	for iteration := 0; iteration < 20000; iteration++ {
		length := random.Intn(512)
		data := make([]byte, length)
		_, _ = random.Read(data)

		func() {
			defer func() {
				if recovered := recover(); recovered != nil {
					t.Fatalf("Decode panicked on random bytes iteration %d: %v", iteration, recovered)
				}
			}()
			_, _ = Decode(data)
			_, _ = DecodeBatch(bytes.NewReader(data))
			_, _ = StreamSpans(bytes.NewReader(data), func(Span) error { return nil })
		}()
	}
}
