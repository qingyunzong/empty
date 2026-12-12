package ply_test

import (
	"bytes"
	"errors"
	"fmt"
	"io"

	"prescreen.local/ps-65b3715d9e/ply"
)

func ExampleDecoder_streaming() {
	stream := bytes.NewReader(encodeExamplePLY())

	dec, err := ply.NewDecoder(stream)
	if err != nil {
		panic(err)
	}

	vertices := 0
	for {
		event, err := dec.Next()
		if errors.Is(err, io.EOF) {
			break
		}
		if err != nil {
			panic(err)
		}
		if event.Kind == ply.EventScalar &&
			dec.Header().Elements[event.ElementIndex].Name == "vertex" {
			vertices++
		}
	}

	fmt.Printf("streamed %d vertex property events\n", vertices)
	// Output: streamed 6 vertex property events
}

func ExampleEncoder() {
	header := &ply.Header{
		Format:  ply.FormatBinaryLittleEndian,
		Version: "1.0",
		Elements: []ply.Element{
			{
				Name:  "vertex",
				Count: 2,
				Properties: []ply.Property{
					{Name: "x", Type: ply.TypeFloat},
					{Name: "y", Type: ply.TypeFloat},
					{Name: "z", Type: ply.TypeFloat},
				},
			},
		},
	}

	var out bytes.Buffer
	enc, err := ply.NewEncoder(&out, header)
	if err != nil {
		panic(err)
	}
	for record := uint64(0); record < 2; record++ {
		if err := enc.WriteRecord(0, record, record+1, record+2); err != nil {
			panic(err)
		}
	}
	if err := enc.Close(); err != nil {
		panic(err)
	}

	dec, err := ply.NewDecoder(bytes.NewReader(out.Bytes()))
	if err != nil {
		panic(err)
	}
	scalars := 0
	for {
		if _, err := dec.Next(); errors.Is(err, io.EOF) {
			break
		} else if err != nil {
			panic(err)
		}
		scalars++
	}
	fmt.Printf("round-tripped %d events from %d bytes\n", scalars, out.Len())
	// Output: round-tripped 8 events from 139 bytes
}

func encodeExamplePLY() []byte {
	header := &ply.Header{
		Format: ply.FormatBinaryLittleEndian,
		Elements: []ply.Element{
			{
				Name:  "vertex",
				Count: 2,
				Properties: []ply.Property{
					{Name: "x", Type: ply.TypeFloat},
					{Name: "y", Type: ply.TypeFloat},
					{Name: "z", Type: ply.TypeFloat},
				},
			},
		},
	}
	var out bytes.Buffer
	enc, err := ply.NewEncoder(&out, header)
	if err != nil {
		panic(err)
	}
	if err := enc.WriteRecord(0, 0, 0, 0); err != nil {
		panic(err)
	}
	if err := enc.WriteRecord(0, 1, 1, 1); err != nil {
		panic(err)
	}
	if err := enc.Close(); err != nil {
		panic(err)
	}
	return out.Bytes()
}
