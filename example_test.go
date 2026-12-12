package tracebatch_test

import (
	"fmt"

	tracebatch "prescreen.local/ps-4dc6edbc18"
)

func ExampleDecode() {
	batch := &tracebatch.Batch{Spans: []tracebatch.Span{{
		TraceID:      tracebatch.TraceID{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f},
		SpanID:       1001,
		ParentSpanID: 0,
		StartTime:    1_700_000_000_000_000_000,
		EndTime:      1_700_000_000_000_001_234,
		Name:         "collector.example",
		Attributes: []tracebatch.Attribute{{
			Key:   "service.name",
			Value: tracebatch.Value{Type: tracebatch.ValueString, String: "otel-collector"},
		}},
	}}}

	encoded, err := tracebatch.Encode(batch)
	if err != nil {
		panic(err)
	}

	decoded, err := tracebatch.Decode(encoded)
	if err != nil {
		panic(err)
	}

	span := decoded.Spans[0]
	fmt.Printf("%s id=%d attrs=%d duration=%dns\n", span.Name, span.SpanID, len(span.Attributes), span.EndTime-span.StartTime)
	// Output: collector.example id=1001 attrs=1 duration=1234ns
}
