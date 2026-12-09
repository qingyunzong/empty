package coaptcp

import (
	"bufio"
	"bytes"
	"testing"
)

func runSplitterOnce(data []byte) {
	scanner := bufio.NewScanner(bytes.NewReader(data))
	scanner.Split(SplitFrame(DefaultMaxFrameSize))
	scanner.Buffer(make([]byte, 64), MaxCoAPOverTCPLen+4)
	for scanner.Scan() {
		// Drain all tokens; scanner.Err is checked implicitly by the loop.
		_ = scanner.Bytes()
	}
	_ = scanner.Err()
}

// FuzzFrameAndMessage drives arbitrary attacker-controlled byte streams
// through every decoding path. The invariant is that malformed input always
// returns an error and never panics or indexes outside the input slice.
func FuzzFrameAndMessage(f *testing.F) {
	seeds := [][]byte{
		{0x00},
		{0xF0},
		{0x19},
		{0xE0, 0xFF, 0xFF},
		{0xD0, 0x00},
		{0x02, 0xFF},
		{0x02, 0xDD, 0xFF, 0xFF},
		{0x02, 0xEE, 0x00, 0x00, 0x00, 0x00},
		{0x02, 0xF0},
		{0x01, 0xAA, 0xBB, 0xCC},
	}
	for _, seed := range seeds {
		f.Add(seed)
	}

	f.Fuzz(func(t *testing.T, data []byte) {
		frame, err := ParseFrame(data, DefaultMaxFrameSize)
		if err == nil {
			msg, parseErr := frame.Parse()
			if parseErr == nil {
				if blockErr := ValidateMessageBlocks(msg); blockErr == nil {
					if _, marshalErr := Marshal(msg); marshalErr != nil {
						t.Fatalf("valid message failed to marshal: %v", marshalErr)
					}
				}
			}
		}

		// Exercise every token-length nibble 0..15 directly.
		for tokenLength := 0; tokenLength <= 15; tokenLength++ {
			_, _ = ParseMessage(data, tokenLength)
		}

		// Exercise the bufio splitter on the same raw stream.
		runSplitterOnce(data)
	})
}

func FuzzMarshalRoundTrip(f *testing.F) {
	f.Add(uint8(2), uint16(11), []byte("host"), []byte("data"), []byte{1, 2})
	f.Fuzz(func(t *testing.T, code uint8, optNum uint16, optValue, payload, token []byte) {
		if len(token) > MaxTokenLen {
			token = token[:MaxTokenLen]
		}
		msg := &Message{
			Code:    Code(code),
			Token:   Token(token),
			Options: Options{{Number: optNum, Value: optValue}},
			Payload: payload,
		}
		wire, err := Marshal(msg)
		if err != nil {
			return
		}
		frame, err := ParseFrame(wire, DefaultMaxFrameSize)
		if err != nil {
			t.Fatalf("ParseFrame: %v", err)
		}
		decoded, err := frame.Parse()
		if err != nil {
			t.Fatalf("Parse: %v", err)
		}
		rewire, err := Marshal(decoded)
		if err != nil {
			t.Fatalf("re-Marshal: %v", err)
		}
		if len(rewire) != len(wire) {
			t.Fatalf("round trip length changed: %d -> %d", len(wire), len(rewire))
		}
	})
}
