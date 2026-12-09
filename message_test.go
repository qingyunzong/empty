package coaptcp

import (
	"bytes"
	"errors"
	"fmt"
	"math/rand"
	"testing"
)

func TestParseEmptyMessage(t *testing.T) {
	msg, err := ParseMessage([]byte{0x00}, 0)
	if err != nil {
		t.Fatalf("ParseMessage: %v", err)
	}
	if !msg.Code.IsEmpty() || len(msg.Options) != 0 || msg.HasPayload {
		t.Fatalf("unexpected empty message: %+v", msg)
	}
}

func TestRejectEmptyCodeWithContent(t *testing.T) {
	if _, err := ParseMessage([]byte{0x00, 0x01}, 1); !errors.Is(err, ErrInvalidCode) {
		t.Fatalf("token case got %v", err)
	}
	// Empty code followed by an option byte.
	if _, err := ParseMessage([]byte{0x00, 0xD1, 0x0D, 0x01, 'a', 0x00}, 0); !errors.Is(err, ErrInvalidCode) {
		t.Fatalf("option case got %v", err)
	}
}

func TestRejectInvalidCode(t *testing.T) {
	for _, code := range []byte{0x20, 0x60, 0xE0, 0xF1, 0xFF} {
		if _, err := ParseMessage([]byte{code}, 0); !errors.Is(err, ErrInvalidCode) {
			t.Fatalf("code 0x%02X got %v", code, err)
		}
	}
	// 0.31 is the highest legal request detail and must be accepted.
	if _, err := ParseMessage([]byte{0x1F}, 0); err != nil {
		t.Fatalf("legal request code 0.31 rejected: %v", err)
	}
	// Class 3 detail 17 (3.17) is a legal response code.
	if _, err := ParseMessage([]byte{0x71}, 0); err != nil {
		t.Fatalf("legal response code 3.17 rejected: %v", err)
	}
}

func TestPayloadMarkerRules(t *testing.T) {
	t.Run("marker with payload", func(t *testing.T) {
		body := []byte{0x02, 0xFF, 'a', 'b'}
		msg, err := ParseMessage(body, 0)
		if err != nil {
			t.Fatalf("ParseMessage: %v", err)
		}
		if !msg.HasPayload || !bytes.Equal(msg.Payload, []byte("ab")) {
			t.Fatalf("payload=%x has=%v", msg.Payload, msg.HasPayload)
		}
	})

	t.Run("empty payload marker rejected", func(t *testing.T) {
		_, err := ParseMessage([]byte{0x02, 0xFF}, 0)
		if !errors.Is(err, ErrPayloadMarker) {
			t.Fatalf("got %v, want ErrPayloadMarker", err)
		}
	})

	t.Run("marshal refuses empty marker", func(t *testing.T) {
		_, err := Marshal(&Message{Code: CodePOST, HasPayload: true})
		if !errors.Is(err, ErrPayloadMarker) {
			t.Fatalf("got %v, want ErrPayloadMarker", err)
		}
	})

	t.Run("no marker means no payload", func(t *testing.T) {
		msg, err := ParseMessage([]byte{0x44}, 0)
		if err != nil {
			t.Fatalf("ParseMessage: %v", err)
		}
		if msg.HasPayload || msg.Payload != nil {
			t.Fatalf("unexpected payload: %x", msg.Payload)
		}
	})
}

func TestOptionDoubleExtensions(t *testing.T) {
	// Delta 13+255=268, length 13+255=268: both use one-byte extensions.
	value := bytes.Repeat([]byte{'v'}, 268)
	body := append([]byte{0x02, 0xDD, 0xFF, 0xFF}, value...)
	msg, err := ParseMessage(body, 0)
	if err != nil {
		t.Fatalf("ParseMessage: %v", err)
	}
	if len(msg.Options) != 1 || msg.Options[0].Number != 268 || !bytes.Equal(msg.Options[0].Value, value) {
		t.Fatalf("option mismatch: %+v", msg.Options)
	}

	// Two-byte extensions: delta 269+, length 269+.
	longValue := bytes.Repeat([]byte{'w'}, 269)
	body2 := append([]byte{0x02, 0xEE, 0x00, 0x00, 0x00, 0x00}, longValue...)
	msg2, err := ParseMessage(body2, 0)
	if err != nil {
		t.Fatalf("ParseMessage long: %v", err)
	}
	if msg2.Options[0].Number != 269 || len(msg2.Options[0].Value) != 269 {
		t.Fatalf("long option mismatch: num=%d len=%d", msg2.Options[0].Number, len(msg2.Options[0].Value))
	}
}

func TestRejectOptionReservedNibble15(t *testing.T) {
	// 0xF0 as an option header uses reserved delta nibble 15.
	_, err := ParseMessage([]byte{0x02, 0xF0}, 0)
	if !errors.Is(err, ErrInvalidOption) {
		t.Fatalf("delta 15 got %v", err)
	}
	// Reserved length nibble 15.
	_, err = ParseMessage([]byte{0x02, 0x0F}, 0)
	if !errors.Is(err, ErrInvalidOption) {
		t.Fatalf("length 15 got %v", err)
	}
}

func TestRejectOptionTruncation(t *testing.T) {
	cases := [][]byte{
		{0x02, 0xDD},                         // missing both extension bytes
		{0x02, 0xDD, 0x01},                   // missing length extension
		{0x02, 0xEE, 0x00, 0x00, 0x00, 0x00}, // 269-byte value missing
		{0x02, 0xD1, 0x00, 0x01, 'a'},        // option number zero after delta
	}
	for i, body := range cases {
		_, err := ParseMessage(body, 0)
		if err == nil {
			t.Fatalf("case %d unexpectedly accepted: %x", i, body)
		}
	}

	// Option number overflow: the first option header 0x30 gives absolute
	// number 3 with zero length; the next header 0xE0 applies the maximum
	// 2-byte delta (65804), pushing the absolute number past 65535.
	overflow := []byte{0x02, 0x30, 0xE0, 0xFF, 0xFF}
	if _, err := ParseMessage(overflow, 0); !errors.Is(err, ErrInvalidOption) {
		t.Fatalf("option number overflow got %v", err)
	}

	// A truncated extended delta must surface as a framing error.
	if _, err := ParseMessage([]byte{0x02, 0xE0, 0xFF}, 0); !errors.Is(err, ErrTruncatedFrame) {
		t.Fatalf("truncated extension got %v", err)
	}
}

func TestTokenBoundary(t *testing.T) {
	token := make(Token, 8)
	for i := range token {
		token[i] = byte(i + 1)
	}
	body := append([]byte{0x01}, token...)
	msg, err := ParseMessage(body, 8)
	if err != nil {
		t.Fatalf("8-byte token: %v", err)
	}
	if !bytes.Equal(msg.Token, token) {
		t.Fatalf("token mismatch: %x", msg.Token)
	}

	if _, err := ParseMessage([]byte{0x01}, 9); !errors.Is(err, ErrTokenTooLong) {
		t.Fatalf("TKL 9 got %v", err)
	}
	if _, err := ParseMessage([]byte{0x01}, 1); !errors.Is(err, ErrTruncatedFrame) {
		t.Fatalf("missing token got %v", err)
	}
}

func TestCanonicalRoundTrip(t *testing.T) {
	original := &Message{
		Code:  CodePUT,
		Token: Token{0xDE, 0xAD},
		Options: Options{
			{Number: 355, Value: []byte{0x01, 0x00}},
			{Number: 11, Value: []byte("example.com")},
			{Number: 11, Value: []byte("second-uri")},
		},
		Payload: []byte("temperature=21.5"),
	}

	wire, err := Marshal(original)
	if err != nil {
		t.Fatalf("Marshal: %v", err)
	}
	// Marshaling twice must produce identical canonical bytes.
	wire2, err := Marshal(original)
	if err != nil {
		t.Fatalf("Marshal second: %v", err)
	}
	if !bytes.Equal(wire, wire2) {
		t.Fatalf("non-deterministic serialization:\n%x\n%x", wire, wire2)
	}

	frame, err := ParseFrame(wire, DefaultMaxFrameSize)
	if err != nil {
		t.Fatalf("ParseFrame: %v", err)
	}
	decoded, err := frame.Parse()
	if err != nil {
		t.Fatalf("Parse: %v", err)
	}
	if decoded.Code != original.Code || !bytes.Equal(decoded.Token, original.Token) ||
		!bytes.Equal(decoded.Payload, original.Payload) || len(decoded.Options) != 3 {
		t.Fatalf("round trip mismatch: %+v", decoded)
	}

	// Options must come out ascending even though they were marshaled unsorted.
	for i := 1; i < len(decoded.Options); i++ {
		if decoded.Options[i].Number < decoded.Options[i-1].Number {
			t.Fatalf("options not ascending: %+v", decoded.Options)
		}
	}

	rewire, err := Marshal(decoded)
	if err != nil {
		t.Fatalf("re-Marshal: %v", err)
	}
	if !bytes.Equal(wire, rewire) {
		t.Fatalf("canonical form not stable:\n%x\n%x", wire, rewire)
	}
}

func TestMarshalLengthNibbleBoundaries(t *testing.T) {
	for _, bodyLen := range []int{12, 13, 268, 269, 65535} {
		t.Run(fmt.Sprintf("len-%d", bodyLen), func(t *testing.T) {
			// The frame body is Code + Payload Marker + payload.
			payload := make([]byte, bodyLen-2)
			msg := &Message{Code: CodePOST, Payload: payload}
			wire, err := Marshal(msg)
			if err != nil {
				t.Fatalf("Marshal: %v", err)
			}
			frame, err := ParseFrame(wire, DefaultMaxFrameSize)
			if err != nil {
				t.Fatalf("ParseFrame: %v", err)
			}
			if frame.Length != len(wire) || len(frame.Body) != bodyLen {
				t.Fatalf("length mismatch frame=%d wire=%d body=%d wantBody=%d", frame.Length, len(wire), len(frame.Body), bodyLen)
			}
		})
	}

	tooLarge := &Message{Code: CodePOST, Payload: make([]byte, MaxCoAPOverTCPLen-1)}
	if _, err := Marshal(tooLarge); !errors.Is(err, ErrFrameTooLong) {
		t.Fatalf("oversize got %v", err)
	}
}

func TestFuzzNeverPanics(t *testing.T) {
	rng := rand.New(rand.NewSource(0x8323))
	for i := 0; i < 20000; i++ {
		n := rng.Intn(40)
		buf := make([]byte, n)
		_, _ = rng.Read(buf)
		// Drive both the framing and message layers; any panic fails the test.
		frame, frameErr := ParseFrame(buf, DefaultMaxFrameSize)
		if frameErr == nil {
			_, _ = frame.Parse()
		}
		_, _ = ParseMessage(buf, rng.Intn(16))
	}
}

func TestConcurrentParsing(t *testing.T) {
	msg := &Message{
		Code:  CodePOST,
		Token: Token{1, 2},
		Options: Options{
			{Number: 11, Value: []byte("h")},
			{Number: 27, Value: []byte{0x00, 0x01, 0x27}},
		},
		Payload: []byte("payload"),
	}
	wire, err := Marshal(msg)
	if err != nil {
		t.Fatalf("Marshal: %v", err)
	}

	done := make(chan error, 64)
	for g := 0; g < 64; g++ {
		go func() {
			for i := 0; i < 200; i++ {
				frame, err := ParseFrame(wire, DefaultMaxFrameSize)
				if err != nil {
					done <- err
					return
				}
				parsed, err := frame.Parse()
				if err != nil {
					done <- err
					return
				}
				if err := ValidateMessageBlocks(parsed); err != nil {
					done <- err
					return
				}
				if _, err := Marshal(parsed); err != nil {
					done <- err
					return
				}
			}
			done <- nil
		}()
	}
	for g := 0; g < 64; g++ {
		if err := <-done; err != nil {
			t.Fatalf("goroutine failure: %v", err)
		}
	}
}
