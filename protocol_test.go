package wsframe

import (
	"bytes"
	"errors"
	"fmt"
	"io"
	"sync"
	"testing"
)

func maskedFrame(opcode Opcode, fin bool, payload []byte) []byte {
	b0 := byte(opcode)
	if fin {
		b0 |= 0x80
	}
	frame := []byte{b0, 0x80 | byte(len(payload)), 0, 0, 0, 0}
	frame = append(frame, payload...)
	return frame
}

func TestReassemblerInterleavedControlFrames(t *testing.T) {
	stream := bytes.NewBuffer(nil)
	stream.Write(maskedFrame(Text, false, []byte("hi")))
	stream.Write(maskedFrame(Ping, true, []byte("p")))
	stream.Write(maskedFrame(Continuation, true, []byte("!")))

	reassembler, err := NewReassembler(stream, Config{Direction: ClientToServer, MaxFramePayload: 64, MaxMessagePayload: 128})
	if err != nil {
		t.Fatal(err)
	}

	event, err := reassembler.ReadEvent()
	if err != nil || event.Kind != ControlEvent || event.Frame.Opcode != Ping || string(event.Frame.Payload) != "p" {
		t.Fatalf("unexpected event: %#v, err=%v", event, err)
	}
	event, err = reassembler.ReadEvent()
	if err != nil || event.Kind != MessageEvent || event.Message.Type != Text || string(event.Message.Payload) != "hi!" {
		t.Fatalf("unexpected event: %#v, err=%v", event, err)
	}
}

func TestProtocolViolations(t *testing.T) {
	tests := []struct {
		name      string
		direction Direction
		frames    []byte
		want      error
	}{
		{"client unmasked", ClientToServer, []byte{0x81, 0x01, 'a'}, ErrMaskRequired},
		{"server masked", ServerToClient, []byte{0x81, 0x81, 0, 0, 0, 0, 'a'}, ErrUnexpectedMask},
		{"rsv bit", ClientToServer, []byte{0x91, 0x81, 0, 0, 0, 0, 'a'}, ErrProtocol},
		{"reserved opcode", ClientToServer, []byte{0x8B, 0x81, 0, 0, 0, 0, 'a'}, ErrInvalidOpcode},
		{"non-minimal 16 bit", ClientToServer, []byte{0x81, 0xFE, 0, 1, 0, 0, 0, 0, 'a'}, ErrProtocol},
		{"non-minimal 64 bit", ClientToServer, []byte{0x81, 0xFF, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 'a'}, ErrProtocol},
		{"fragmented ping", ClientToServer, []byte{0x09, 0x81, 0, 0, 0, 0, 'a'}, ErrProtocol},
		{"oversized control", ClientToServer, append([]byte{0x89, 0xFE, 0, 126, 0, 0, 0, 0}, make([]byte, 126)...), ErrProtocol},
		{"continuation without start", ClientToServer, []byte{0x80, 0x80, 0, 0, 0, 0}, ErrProtocol},
		{"nested data start", ClientToServer, append(maskedFrame(Text, false, []byte("a")), maskedFrame(Binary, true, nil)...), ErrProtocol},
		{"invalid close code", ClientToServer, []byte{0x88, 0x82, 0, 0, 0, 0, 0x03, 0xEC}, ErrInvalidCloseFrame},
		{"invalid close utf8", ClientToServer, []byte{0x88, 0x83, 0, 0, 0, 0, 0x03, 0xE8, 0xFF}, ErrInvalidCloseFrame},
		{"one byte close", ClientToServer, []byte{0x88, 0x81, 0, 0, 0, 0, 1}, ErrInvalidCloseFrame},
	}

	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			decoder, err := NewDecoder(bytes.NewReader(tt.frames), Config{Direction: tt.direction, MaxFramePayload: 1024})
			if err != nil {
				t.Fatal(err)
			}
			if tt.name == "nested data start" {
				if _, err = decoder.ReadFrame(); err != nil {
					t.Fatal(err)
				}
			}
			_, err = decoder.ReadFrame()
			if !errors.Is(err, tt.want) {
				t.Fatalf("got %v, want %v", err, tt.want)
			}
		})
	}
}

func TestUTF8AcrossFrameBoundaries(t *testing.T) {
	valid := bytes.NewBuffer(nil)
	valid.Write(maskedFrame(Text, false, []byte{0xE4, 0xB8}))
	valid.Write(maskedFrame(Continuation, true, []byte{0xAD}))

	decoder, err := NewDecoder(bytes.NewReader(valid.Bytes()), Config{Direction: ClientToServer, MaxFramePayload: 64})
	if err != nil {
		t.Fatal(err)
	}
	if _, err = decoder.ReadFrame(); err != nil {
		t.Fatal(err)
	}
	frame, err := decoder.ReadFrame()
	if err != nil || len(frame.Payload) != 1 || frame.Payload[0] != 0xAD {
		t.Fatalf("frame=%v err=%v", frame, err)
	}

	invalid := bytes.NewBuffer(nil)
	invalid.Write(maskedFrame(Text, false, []byte{0xE4}))
	invalid.Write(maskedFrame(Continuation, true, []byte{0x80}))
	decoder, err = NewDecoder(bytes.NewReader(invalid.Bytes()), Config{Direction: ClientToServer, MaxFramePayload: 64})
	if err != nil {
		t.Fatal(err)
	}
	if _, err = decoder.ReadFrame(); err != nil {
		t.Fatal(err)
	}
	_, err = decoder.ReadFrame()
	if !errors.Is(err, ErrUTF8) {
		t.Fatalf("got %v, want ErrUTF8", err)
	}
}

func TestTruncatedUTF8AtEnd(t *testing.T) {
	decoder, err := NewDecoder(bytes.NewReader(maskedFrame(Text, true, []byte{0xE4})), Config{Direction: ClientToServer})
	if err != nil {
		t.Fatal(err)
	}
	_, err = decoder.ReadFrame()
	if !errors.Is(err, ErrUTF8) {
		t.Fatalf("got %v, want ErrUTF8", err)
	}
}

func TestEncoderDecoderRoundTrip(t *testing.T) {
	var encoded bytes.Buffer
	encoder, err := NewEncoder(&encoded, Config{Direction: ClientToServer})
	if err != nil {
		t.Fatal(err)
	}
	if err := encoder.WriteMessage(Text, []byte("hello 世界")); err != nil {
		t.Fatal(err)
	}
	if err := encoder.WriteControl(Ping, []byte("ping")); err != nil {
		t.Fatal(err)
	}

	decoder, err := NewDecoder(bytes.NewReader(encoded.Bytes()), Config{Direction: ClientToServer})
	if err != nil {
		t.Fatal(err)
	}
	frame, err := decoder.ReadFrame()
	if err != nil || string(frame.Payload) != "hello 世界" || !frame.Masked {
		t.Fatalf("frame=%#v err=%v", frame, err)
	}
	frame, err = decoder.ReadFrame()
	if err != nil || frame.Opcode != Ping || string(frame.Payload) != "ping" {
		t.Fatalf("frame=%#v err=%v", frame, err)
	}
}

func TestEncoderRejectsInvalidFragmentedUTF8UntilEnd(t *testing.T) {
	var output bytes.Buffer
	encoder, err := NewEncoder(&output, Config{Direction: ClientToServer})
	if err != nil {
		t.Fatal(err)
	}
	if err := encoder.WriteFrame(&Frame{Fin: false, Opcode: Text, Payload: []byte{0xE4}}); err != nil {
		t.Fatal(err)
	}
	err = encoder.WriteFrame(&Frame{Fin: true, Opcode: Continuation, Payload: []byte{0x80}})
	if !errors.Is(err, ErrUTF8) {
		t.Fatalf("got %v, want ErrUTF8", err)
	}
}

func TestConcurrentEncoder(t *testing.T) {
	var output bytes.Buffer
	encoder, err := NewEncoder(&output, Config{Direction: ServerToClient, MaxFramePayload: 1024})
	if err != nil {
		t.Fatal(err)
	}

	var wg sync.WaitGroup
	for goroutineID := 0; goroutineID < 32; goroutineID++ {
		wg.Add(1)
		go func(id int) {
			defer wg.Done()
			payload := []byte(fmt.Sprintf("message-%d", id))
			for i := 0; i < 100; i++ {
				if err := encoder.WriteControl(Ping, payload); err != nil {
					t.Error(err)
					return
				}
			}
		}(goroutineID)
	}
	wg.Wait()

	decoder, err := NewDecoder(bytes.NewReader(output.Bytes()), Config{Direction: ServerToClient})
	if err != nil {
		t.Fatal(err)
	}
	count := 0
	for {
		frame, err := decoder.ReadFrame()
		if errors.Is(err, io.EOF) {
			break
		}
		if err != nil {
			t.Fatal(err)
		}
		if frame.Opcode != Ping || len(frame.Payload) == 0 {
			t.Fatalf("bad frame: %#v", frame)
		}
		count++
	}
	if count != 3200 {
		t.Fatalf("decoded %d frames, want 3200", count)
	}
}
