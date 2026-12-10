package wsframe

import (
	"bytes"
	"errors"
	"testing"
)

func TestStrictUTF8Violations(t *testing.T) {
	payloads := [][]byte{
		{0xC0, 0xAF},
		{0xE0, 0x80, 0xAF},
		{0xED, 0xA0, 0x80},
		{0xF0, 0x80, 0x80, 0xAF},
		{0xF4, 0x90, 0x80, 0x80},
		{0xF5, 0x80, 0x80, 0x80},
		{0xFE},
		{0xFF},
		{0xE4, 0x00, 0xAD},
		{0xE4, 0xB8, 0x00},
	}

	for _, payload := range payloads {
		decoder, err := NewDecoder(bytes.NewReader(maskedFrame(Text, true, payload)), Config{Direction: ClientToServer})
		if err != nil {
			t.Fatal(err)
		}
		if _, err := decoder.ReadFrame(); !errors.Is(err, ErrUTF8) {
			t.Fatalf("payload % X: got %v, want ErrUTF8", payload, err)
		}
	}
}

func TestUTF8StateSurvivesInterleavedControlFrame(t *testing.T) {
	stream := bytes.NewBuffer(nil)
	stream.Write(maskedFrame(Text, false, []byte{0xE4, 0xB8}))
	stream.Write(maskedFrame(Ping, true, []byte("keep-alive")))
	stream.Write(maskedFrame(Continuation, true, []byte{0xAD}))

	decoder, err := NewDecoder(bytes.NewReader(stream.Bytes()), Config{Direction: ClientToServer, MaxFramePayload: 64})
	if err != nil {
		t.Fatal(err)
	}
	if _, err = decoder.ReadFrame(); err != nil {
		t.Fatal(err)
	}
	frame, err := decoder.ReadFrame()
	if err != nil || frame.Opcode != Ping {
		t.Fatalf("frame=%#v err=%v", frame, err)
	}
	frame, err = decoder.ReadFrame()
	if err != nil || len(frame.Payload) != 1 || frame.Payload[0] != 0xAD {
		t.Fatalf("frame=%#v err=%v", frame, err)
	}
}

func TestOversizedLengthRejectedBeforePayloadRead(t *testing.T) {
	frame := []byte{
		0x81, 0xFF,
		0x7F, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
	}
	decoder, err := NewDecoder(bytes.NewReader(frame), Config{Direction: ClientToServer, MaxFramePayload: 1024})
	if err != nil {
		t.Fatal(err)
	}
	_, err = decoder.ReadFrame()
	if !errors.Is(err, ErrFrameTooLarge) {
		t.Fatalf("got %v, want ErrFrameTooLarge", err)
	}
}

func TestProtocolViolationsAreSplitIndependent(t *testing.T) {
	invalidFrames := [][]byte{
		{0x81, 0x01, 'a'},
		{0x91, 0x81, 0, 0, 0, 0, 'a'},
		{0x81, 0xFE, 0, 1, 0, 0, 0, 0, 'a'},
		{0x09, 0x81, 0, 0, 0, 0, 'a'},
	}

	for _, frame := range invalidFrames {
		for split := 1; split <= len(frame); split++ {
			decoder, err := NewDecoder(&splitReader{data: append([]byte(nil), frame...), splitSize: split}, Config{Direction: ClientToServer})
			if err != nil {
				t.Fatal(err)
			}
			if _, err := decoder.ReadFrame(); err == nil {
				t.Fatalf("frame % X split %d: expected protocol error", frame, split)
			}
		}
	}
}

func TestControlFrameLengthRejectedUsingExtendedHeader(t *testing.T) {
	payload := make([]byte, 126)
	frame := append([]byte{0x89, 0xFE, 0, 126}, payload...)
	decoder, err := NewDecoder(bytes.NewReader(frame), Config{Direction: ServerToClient, MaxFramePayload: 1024})
	if err != nil {
		t.Fatal(err)
	}
	_, err = decoder.ReadFrame()
	if !errors.Is(err, ErrProtocol) {
		t.Fatalf("got %v, want ErrProtocol", err)
	}
}

func TestReassemblerMessageLimit(t *testing.T) {
	stream := bytes.NewBuffer(nil)
	stream.Write(maskedFrame(Binary, false, []byte("1234")))
	stream.Write(maskedFrame(Continuation, true, []byte("56")))

	reassembler, err := NewReassembler(stream, Config{Direction: ClientToServer, MaxFramePayload: 4, MaxMessagePayload: 5})
	if err != nil {
		t.Fatal(err)
	}
	_, err = reassembler.ReadEvent()
	if !errors.Is(err, ErrMessageTooLarge) {
		t.Fatalf("got %v, want ErrMessageTooLarge", err)
	}
}

func TestEncoderMessageLimit(t *testing.T) {
	var output bytes.Buffer
	encoder, err := NewEncoder(&output, Config{Direction: ServerToClient, MaxFramePayload: 4, MaxMessagePayload: 5})
	if err != nil {
		t.Fatal(err)
	}
	if err := encoder.WriteFrame(&Frame{Fin: false, Opcode: Binary, Payload: []byte("1234")}); err != nil {
		t.Fatal(err)
	}
	err = encoder.WriteFrame(&Frame{Fin: true, Opcode: Continuation, Payload: []byte("56")})
	if !errors.Is(err, ErrMessageTooLarge) {
		t.Fatalf("got %v, want ErrMessageTooLarge", err)
	}
}

func TestEncoderProducesMinimalLengths(t *testing.T) {
	tests := []struct {
		payloadSize int
		lengthByte  byte
		headerSize  int
	}{
		{125, 125, 2},
		{126, 126, 4},
		{65535, 126, 4},
		{65536, 127, 10},
	}

	for _, tt := range tests {
		var output bytes.Buffer
		encoder, err := NewEncoder(&output, Config{Direction: ServerToClient, MaxFramePayload: tt.payloadSize, MaxMessagePayload: tt.payloadSize})
		if err != nil {
			t.Fatal(err)
		}
		if err := encoder.WriteMessage(Binary, make([]byte, tt.payloadSize)); err != nil {
			t.Fatal(err)
		}
		encoded := output.Bytes()
		if encoded[1] != tt.lengthByte || len(encoded) != tt.headerSize+tt.payloadSize {
			t.Fatalf("payload %d: got length byte %#x and total %d", tt.payloadSize, encoded[1], len(encoded))
		}
	}
}

func TestEncoderRecoversAfterInvalidTextFragment(t *testing.T) {
	var output bytes.Buffer
	encoder, err := NewEncoder(&output, Config{Direction: ClientToServer, MaxFramePayload: 16, MaxMessagePayload: 32})
	if err != nil {
		t.Fatal(err)
	}
	if err := encoder.WriteFrame(&Frame{Fin: false, Opcode: Text, Payload: []byte{0xE4}}); err != nil {
		t.Fatal(err)
	}
	if err := encoder.WriteFrame(&Frame{Fin: true, Opcode: Continuation, Payload: []byte{0x80}}); !errors.Is(err, ErrUTF8) {
		t.Fatalf("got %v, want ErrUTF8", err)
	}
	output.Reset()
	if err := encoder.WriteMessage(Text, []byte("ok")); err != nil {
		t.Fatalf("encoder did not recover: %v", err)
	}

	decoder, err := NewDecoder(bytes.NewReader(output.Bytes()), Config{Direction: ClientToServer, MaxFramePayload: 16})
	if err != nil {
		t.Fatal(err)
	}
	frame, err := decoder.ReadFrame()
	if err != nil || string(frame.Payload) != "ok" {
		t.Fatalf("frame=%#v err=%v", frame, err)
	}
}

func TestServerEncoderNeverMasks(t *testing.T) {
	var output bytes.Buffer
	encoder, err := NewEncoder(&output, Config{Direction: ServerToClient})
	if err != nil {
		t.Fatal(err)
	}
	if err := encoder.WriteMessage(Binary, []byte("abc")); err != nil {
		t.Fatal(err)
	}
	if output.Bytes()[1]&0x80 != 0 {
		t.Fatalf("server frame is masked: % X", output.Bytes())
	}
}
