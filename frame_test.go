package coaptcp

import (
	"bufio"
	"bytes"
	"errors"
	"io"
	"strings"
	"testing"
)

func mustFrame(t *testing.T, bodyLen, tokenLength int, body ...byte) []byte {
	t.Helper()
	header, err := encodeFrameHeader(bodyLen, tokenLength, 0)
	if err != nil {
		t.Fatalf("encodeFrameHeader: %v", err)
	}
	return append(header, body...)
}

func TestDecodeFrameHeaderLengthExtensions(t *testing.T) {
	cases := []struct {
		name   string
		wire   []byte
		length int
	}{
		{"nibble 0..12", []byte{0xC0}, 12},
		{"nibble 13", []byte{0xD0, 0x00}, 13},
		{"nibble 13 max", []byte{0xD0, 0xFF}, 268},
		{"nibble 14 min", []byte{0xE0, 0x00, 0x00}, 269},
		// Nibble 14 adds 269, so ext 65266 (0xFE F2) yields 65535.
		{"nibble 14 max", []byte{0xE0, 0xFE, 0xF2}, 65535},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			info, headerLen, err := parseFrameHeader(tc.wire, DefaultMaxFrameSize)
			if err != nil {
				t.Fatalf("unexpected error: %v", err)
			}
			if info.length != tc.length || headerLen != len(tc.wire) {
				t.Fatalf("got length=%d headerLen=%d, want %d/%d", info.length, headerLen, tc.length, len(tc.wire))
			}
		})
	}
}

func TestRejectMalformedHeaders(t *testing.T) {
	cases := []struct {
		name string
		wire []byte
		want error
	}{
		{"reserved nibble 15", []byte{0xF0}, ErrLengthOverflow},
		{"zero length", []byte{0x00}, ErrZeroLength},
		{"tkl 9", []byte{0x09}, ErrTokenTooLong},
		{"tkl 15", []byte{0x0F}, ErrTokenTooLong},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			_, _, err := parseFrameHeader(tc.wire, DefaultMaxFrameSize)
			if !errors.Is(err, tc.want) {
				t.Fatalf("got %v, want %v", err, tc.want)
			}
		})
	}

	t.Run("nibble 13 truncated", func(t *testing.T) {
		reader := NewFrameReader(bytes.NewReader([]byte{0xD0}), 0)
		if _, err := reader.ReadFrame(); !errors.Is(err, ErrTruncatedFrame) {
			t.Fatalf("got %v, want ErrTruncatedFrame", err)
		}
	})
	t.Run("nibble 14 truncated one byte", func(t *testing.T) {
		reader := NewFrameReader(bytes.NewReader([]byte{0xE0, 0x01}), 0)
		if _, err := reader.ReadFrame(); !errors.Is(err, ErrTruncatedFrame) {
			t.Fatalf("got %v, want ErrTruncatedFrame", err)
		}
	})
}

func TestFrameSizeLimit(t *testing.T) {
	// Declares 269 bytes, limit of 128 must reject before body allocation.
	wire := []byte{0xE0, 0x00, 0x00}
	_, _, err := parseFrameHeader(wire, 128)
	if !errors.Is(err, ErrFrameTooLong) {
		t.Fatalf("got %v, want ErrFrameTooLong", err)
	}

	reader := NewFrameReader(bytes.NewReader(wire), 128)
	if _, err := reader.ReadFrame(); !errors.Is(err, ErrFrameTooLong) {
		t.Fatalf("ReadFrame got %v, want ErrFrameTooLong", err)
	}
}

func TestReadFrameRejectsTokenNibble(t *testing.T) {
	// First byte 0x19: length 1, TKL 9 (illegal). The body must never be
	// trusted because the header alone is malformed.
	reader := NewFrameReader(bytes.NewReader([]byte{0x19, 0x01}), 0)
	frame, err := reader.ReadFrame()
	if !errors.Is(err, ErrTokenTooLong) {
		t.Fatalf("got frame=%v err=%v, want ErrTokenTooLong", frame, err)
	}

	if _, err := ParseFrame([]byte{0x19, 0x01}, DefaultMaxFrameSize); !errors.Is(err, ErrTokenTooLong) {
		t.Fatalf("ParseFrame did not reject TKL nibble: %v", err)
	}
}

func TestReadFrameSegmentedStream(t *testing.T) {
	frame := mustFrame(t, 3, 1, 0x01, 0xAA, 0xBB)
	pr, pw := io.Pipe()
	go func() {
		for _, b := range frame {
			_, _ = pw.Write([]byte{b})
		}
		_ = pw.Close()
	}()

	reader := NewFrameReader(pr, 0)
	got, err := reader.ReadFrame()
	if err != nil {
		t.Fatalf("ReadFrame: %v", err)
	}
	if got.Length != len(frame) || !bytes.Equal(got.Body, frame[1:]) || got.TokenLength != 1 {
		t.Fatalf("frame mismatch: %+v body=%x", got, got.Body)
	}
	if _, err := reader.ReadFrame(); !errors.Is(err, io.EOF) {
		t.Fatalf("second read got %v, want EOF", err)
	}
}

func TestReadFrameTruncated(t *testing.T) {
	frame := mustFrame(t, 5, 0, 0x01, 0x02)
	reader := NewFrameReader(bytes.NewReader(frame), 0)
	_, err := reader.ReadFrame()
	if !errors.Is(err, ErrTruncatedFrame) {
		t.Fatalf("got %v, want ErrTruncatedFrame", err)
	}
}

func TestSplitFrameCoalescedAndPartial(t *testing.T) {
	first := mustFrame(t, 2, 0, 0x01, 0x00)
	second := mustFrame(t, 1, 0, 0x44)
	stream := append(append([]byte{}, first...), second...)

	// Feed the scanner one byte at a time to prove arbitrary segmentation.
	scanner := bufio.NewScanner(slowReader{r: bytes.NewReader(stream)})
	scanner.Split(SplitFrame(DefaultMaxFrameSize))
	scanner.Buffer(make([]byte, 128), MaxCoAPOverTCPLen+4)

	var frames [][]byte
	for scanner.Scan() {
		token := append([]byte(nil), scanner.Bytes()...)
		frames = append(frames, token)
	}
	if err := scanner.Err(); err != nil {
		t.Fatalf("scanner: %v", err)
	}
	if len(frames) != 2 || !bytes.Equal(frames[0], first) || !bytes.Equal(frames[1], second) {
		t.Fatalf("frames=%x want %x | %x", frames, first, second)
	}
}

func TestSplitFrameRejectsBadHeader(t *testing.T) {
	scanner := bufio.NewScanner(strings.NewReader("\xf0rest"))
	scanner.Split(SplitFrame(DefaultMaxFrameSize))
	if scanner.Scan() {
		t.Fatalf("scan unexpectedly succeeded: %x", scanner.Bytes())
	}
	if !errors.Is(scanner.Err(), ErrLengthOverflow) {
		t.Fatalf("got %v, want ErrLengthOverflow", scanner.Err())
	}
}

func TestParseFrameTrailingBytes(t *testing.T) {
	frame := mustFrame(t, 1, 0, 0x44, 0x99)
	if _, err := ParseFrame(frame, DefaultMaxFrameSize); !errors.Is(err, ErrTrailingBytes) {
		t.Fatalf("got %v, want ErrTrailingBytes", err)
	}
}

func TestWriteMessageRoundTrip(t *testing.T) {
	msg := &Message{
		Code:    CodePOST,
		Token:   Token{1, 2, 3, 4, 5, 6, 7, 8},
		Options: Options{{Number: 11, Value: []byte("coap://host")}},
		Payload: []byte("hello"),
	}
	wire, err := Marshal(msg)
	if err != nil {
		t.Fatalf("Marshal: %v", err)
	}
	frame, err := ParseFrame(wire, DefaultMaxFrameSize)
	if err != nil {
		t.Fatalf("ParseFrame: %v", err)
	}
	decoded, err := frame.Parse()
	if err != nil {
		t.Fatalf("Parse: %v", err)
	}
	if decoded.Code != CodePOST || !bytes.Equal(decoded.Token, msg.Token) ||
		!bytes.Equal(decoded.Payload, msg.Payload) || !decoded.HasPayload {
		t.Fatalf("round trip mismatch: %+v", decoded)
	}

	var buf bytes.Buffer
	writer := NewFrameWriter(&buf)
	if err := writer.WriteMessage(msg); err != nil {
		t.Fatalf("WriteMessage: %v", err)
	}
	if !bytes.Equal(buf.Bytes(), wire) {
		t.Fatalf("writer bytes %x != marshal %x", buf.Bytes(), wire)
	}
}

// slowReader returns one byte per Read call.
type slowReader struct{ r *bytes.Reader }

func (s slowReader) Read(p []byte) (int, error) {
	if len(p) == 0 {
		return 0, nil
	}
	var one [1]byte
	n, err := s.r.Read(one[:])
	if n == 1 {
		p[0] = one[0]
	}
	return n, err
}
