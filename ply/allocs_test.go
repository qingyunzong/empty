package ply

import (
	"bytes"
	"testing"
)

func TestDecodeAllocationCeiling(t *testing.T) {
	data := makeVertexData(t, 1000)

	allocs := testing.AllocsPerRun(10, func() {
		dec, err := NewDecoder(bytes.NewReader(data))
		if err != nil {
			t.Fatal(err)
		}
		for {
			if _, err := dec.Next(); err != nil {
				break
			}
		}
	})

	// Header parsing uses a handful of bounded slices/maps; the per-event
	// body loop itself must not allocate.
	if allocs > 60 {
		t.Fatalf("decode made %.0f allocations, expected <= 60", allocs)
	}
}

func TestHeaderAndEventReuse(t *testing.T) {
	data := encodeSample(t, sampleHeader(FormatBinaryLittleEndian))
	dec, err := NewDecoder(bytes.NewReader(data))
	if err != nil {
		t.Fatal(err)
	}

	first, err := dec.Next()
	if err != nil {
		t.Fatal(err)
	}
	second, err := dec.Next()
	if err != nil {
		t.Fatal(err)
	}
	if first != second {
		t.Fatal("Next must return the same reused Event pointer")
	}
}
