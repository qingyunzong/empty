package sctp

import (
	"encoding/binary"
	"errors"
	"testing"
)

func TestParameters(t *testing.T) {
	area := []byte{
		0x00, 0x05, 0x00, 0x08,
		0x01, 0x02, 0x03, 0x04,
		0x00, 0x06, 0x00,
	}
	var params []Parameter
	err := IterateParameters(area, func(index int, p Parameter) error {
		params = append(params, p)
		return nil
	})
	if !errors.Is(err, ErrParameterTooShort) {
		t.Fatalf("short parameter err = %v", err)
	}
	if len(params) != 1 || params[0].Type != 5 || len(params[0].Value) != 4 {
		t.Fatalf("parameter mismatch: %+v", params)
	}

	overflow := []byte{0x00, 0x09, 0x00, 0x08, 0x01}
	if err := IterateParameters(overflow, func(int, Parameter) error { return nil }); !errors.Is(err, ErrParameterOverflow) {
		t.Fatalf("overflow err = %v", err)
	}

	smallLength := []byte{0x00, 0x09, 0x00, 0x03}
	if err := IterateParameters(smallLength, func(int, Parameter) error { return nil }); !errors.Is(err, ErrParameterLengthTooSmall) {
		t.Fatalf("small length err = %v", err)
	}

	padOverflow := []byte{0x00, 0x09, 0x00, 0x05, 0x01, 0x00}
	if err := IterateParameters(padOverflow, func(int, Parameter) error { return nil }); !errors.Is(err, ErrParameterPaddingOverflow) {
		t.Fatalf("padding overflow err = %v", err)
	}
}

func TestINITAndDATA(t *testing.T) {
	initValue := make([]byte, initFixedLength+4)
	binary.BigEndian.PutUint32(initValue[0:], 99)
	binary.BigEndian.PutUint16(initValue[8:], 4)
	binary.BigEndian.PutUint16(initValue[10:], 8)
	initChunk := Chunk{Type: ChunkInit, Value: initValue}
	init, err := ParseINIT(initChunk)
	if err != nil {
		t.Fatalf("ParseINIT: %v", err)
	}
	if init.InitiateTag != 99 || init.OutboundStreams != 4 || init.InboundStreams != 8 ||
		len(init.Parameters) != 4 {
		t.Fatalf("INIT mismatch: %+v", init)
	}

	roundTrip := init.Chunk(ChunkInit, 0)
	if roundTrip.Type != ChunkInit || len(roundTrip.Value) != len(initValue) {
		t.Fatalf("INIT chunk round trip mismatch")
	}

	shortChunk := Chunk{Type: ChunkInit, Value: make([]byte, initFixedLength-1)}
	if _, err := ParseINIT(shortChunk); !errors.Is(err, ErrINITTooShort) {
		t.Fatalf("short INIT err = %v", err)
	}

	dataValue := make([]byte, dataFixedLength+3)
	binary.BigEndian.PutUint32(dataValue[0:], 55)
	dataChunk := Chunk{Type: ChunkPayloadData, Value: dataValue}
	data, err := ParseDATA(dataChunk)
	if err != nil {
		t.Fatalf("ParseDATA: %v", err)
	}
	if data.TSN != 55 || len(data.UserData) != 3 {
		t.Fatalf("DATA mismatch: %+v", data)
	}

	shortData := Chunk{Type: ChunkPayloadData, Value: make([]byte, dataFixedLength-1)}
	if _, err := ParseDATA(shortData); !errors.Is(err, ErrDATATooShort) {
		t.Fatalf("short DATA err = %v", err)
	}

	if _, err := ParseDATA(initChunk); !errors.Is(err, ErrChunkTypeMismatch) {
		t.Fatalf("DATA type mismatch err = %v", err)
	}
	if _, err := ParseINIT(dataChunk); !errors.Is(err, ErrChunkTypeMismatch) {
		t.Fatalf("INIT type mismatch err = %v", err)
	}
}
