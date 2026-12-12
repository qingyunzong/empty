package tracebatch

import (
	"bytes"
	"errors"
	"io"
	"reflect"
	"testing"
)

func TestDecoderNextSpanAcrossChunkedBatches(t *testing.T) {
	batch := richBatch()
	encoded, err := Encode(batch)
	if err != nil {
		t.Fatal(err)
	}
	twoBatches := append(append([]byte{}, encoded...), encoded...)
	decoder := NewDecoder(&chunkReader{data: twoBatches, chunk: 1})

	var got []Span
	for {
		span, err := decoder.NextSpan()
		if errors.Is(err, io.EOF) {
			break
		}
		if err != nil {
			t.Fatalf("NextSpan: %v", err)
		}
		got = append(got, span)
	}

	if len(got) != len(batch.Spans)*2 {
		t.Fatalf("NextSpan returned %d spans", len(got))
	}
	if !reflect.DeepEqual(got[:len(batch.Spans)], batch.Spans) {
		t.Fatal("first batch from NextSpan differs")
	}
	if !reflect.DeepEqual(got[len(batch.Spans):], batch.Spans) {
		t.Fatal("second batch from NextSpan differs")
	}
}

func TestDecoderNextSpanRejectsCycle(t *testing.T) {
	data, err := Encode(&Batch{Spans: []Span{
		{SpanID: 1, ParentSpanID: 2, StartTime: 0, EndTime: 1},
		{SpanID: 2, ParentSpanID: 1, StartTime: 0, EndTime: 1},
	}})
	if err != nil {
		t.Fatal(err)
	}
	decoder := NewDecoder(bytes.NewReader(data))
	if _, err := decoder.NextSpan(); err != nil {
		t.Fatalf("first span: %v", err)
	}
	_, err = decoder.NextSpan()
	if !errors.Is(err, ErrParentCycle) {
		t.Fatalf("second NextSpan error = %v", err)
	}
}
