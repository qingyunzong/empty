package natswire

import (
	"bytes"
	"errors"
	"testing"
)

func TestDefaultCeilings(t *testing.T) {
	cfg := DefaultConfig()
	if cfg.MaxBuffer != DefaultMaxBuffer || cfg.MaxPayload != DefaultMaxPayload ||
		cfg.MaxControlLine != DefaultMaxControlLine {
		t.Fatalf("unexpected defaults: %+v", cfg)
	}
	if cfg.MaxBuffer > 4*1024*1024 {
		t.Fatalf("default buffer %d exceeds four megabytes", cfg.MaxBuffer)
	}

	dec := mustDecoder(t, cfg)
	// A single giant chunk for one incomplete frame must never push
	// retained bytes past the four-megabyte ceiling.
	giant := bytes.Repeat([]byte("A"), DefaultMaxBuffer+1024)
	err := dec.Feed(giant, func(*Message) {})
	if !errors.Is(err, ErrControlLineTooLong) && !errors.Is(err, ErrBufferLimit) {
		t.Fatalf("giant chunk: got %v", err)
	}
	if dec.Buffered() > cfg.MaxBuffer {
		t.Fatalf("retained %d bytes, ceiling is %d", dec.Buffered(), cfg.MaxBuffer)
	}
}

func TestMaxPayloadFrameAtLimit(t *testing.T) {
	cfg := Config{MaxControlLine: 256, MaxBuffer: 4096, MaxPayload: 1024}
	payload := bytes.Repeat([]byte("p"), cfg.MaxPayload)
	wire := append([]byte("PUB a b 1024\r\n"), payload...)
	wire = append(wire, '\r', '\n')

	dec := mustDecoder(t, cfg)
	msg := decodeWith(t, dec, wire)
	if len(msg.Data) != cfg.MaxPayload {
		t.Fatalf("decoded %d payload bytes", len(msg.Data))
	}

	// One byte over the declared payload ceiling is rejected at the
	// control line, before buffering the oversized body.
	over := []byte("PUB a b 1025\r\n")
	dec = mustDecoder(t, cfg)
	if err := dec.Feed(over, func(*Message) {}); !errors.Is(err, ErrPayloadTooLarge) {
		t.Fatalf("over-limit declaration: got %v", err)
	}
}

func TestHpubHeaderBoundary(t *testing.T) {
	header := []byte("NATS/1.0 200 OK\r\n\r\n")
	body := []byte("x")
	data := append(append([]byte(nil), header...), body...)
	wire := append([]byte("HPUB a b "),
		[]byte(itoa(len(header))+" "+itoa(len(data))+"\r\n")...)
	wire = append(wire, data...)
	wire = append(wire, '\r', '\n')

	msg := decodeOne(t, wire)
	if msg.Op != OpHPub || len(msg.Header) != len(header) || string(msg.Body) != "x" {
		t.Fatalf("bad HPUB split: %+v", msg)
	}

	// Zero-length header is legal and yields an empty Header slice.
	zeroWire := []byte("HPUB a b 0 3\r\nabc\r\n")
	zero := decodeOne(t, zeroWire)
	if zero.HeaderLen != 0 || len(zero.Header) != 0 || string(zero.Body) != "abc" {
		t.Fatalf("zero header split: %+v", zero)
	}
}

func itoa(n int) string {
	if n == 0 {
		return "0"
	}
	var digits [20]byte
	i := len(digits)
	for n > 0 {
		i--
		digits[i] = byte('0' + n%10)
		n /= 10
	}
	return string(digits[i:])
}

func TestConfigValidation(t *testing.T) {
	if _, err := NewDecoder(Config{MaxControlLine: 8, MaxBuffer: 4}); !errors.Is(err, ErrBufferLimit) {
		t.Fatalf("control line over buffer: got %v", err)
	}
	// Payload above the buffer ceiling is clamped, not rejected.
	dec, err := NewDecoder(Config{MaxControlLine: 16, MaxBuffer: 64, MaxPayload: 4096})
	if err != nil {
		t.Fatalf("clamp config: %v", err)
	}
	if dec.cfg.MaxPayload != 64 {
		t.Fatalf("payload not clamped: %d", dec.cfg.MaxPayload)
	}
}
