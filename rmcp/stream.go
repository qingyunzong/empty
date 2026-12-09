package rmcp

import (
	"encoding/binary"
	"errors"
	"fmt"
	"io"
)

// StreamDecoder frames RMCP messages from a byte stream (for example a TCP
// relay or a piped capture). The native RMCP transport is UDP, where a
// service reads one datagram and calls ParseDatagram instead.
//
// StreamDecoder is not safe for concurrent ReadPacket calls on the same
// instance; the underlying Parse function it uses is stateless and safe for
// concurrent use across decoders/goroutines.
type StreamDecoder struct {
	r   io.Reader
	cfg Config
}

// NewStreamDecoder creates a streaming decoder with the given options.
func NewStreamDecoder(r io.Reader, opts ...Option) *StreamDecoder {
	cfg := DefaultConfig()
	applyOptions(&cfg, opts)
	return &StreamDecoder{r: r, cfg: cfg}
}

// ReadPacket reads exactly one RMCP message and returns the validated Packet.
// It returns io.EOF (unwrapped) at a clean stream boundary with no leading
// bytes; a partial header yields a *ValidationError wrapping
// io.ErrUnexpectedEOF.
func (d *StreamDecoder) ReadPacket() (*Packet, error) {
	var rmcpHeader [4]byte
	n, err := io.ReadFull(d.r, rmcpHeader[:])
	if err != nil {
		if errors.Is(err, io.EOF) && n == 0 {
			return nil, io.EOF
		}
		if errors.Is(err, io.ErrUnexpectedEOF) {
			return nil, &ValidationError{
				Code:   CodeTruncated,
				Offset: n,
				Field:  "rmcp_header",
				Detail: fmt.Sprintf("short RMCP header in stream: %d of 4 bytes", n),
			}
		}
		return nil, err
	}

	classByte := rmcpHeader[3]
	if classByte&ClassACKFlag != 0 {
		return Parse(rmcpHeader[:], WithConfig(d.cfg))
	}

	switch ClassCode(classByte & ClassCodeMask) {
	case ClassASF:
		// ASF fixed header after RMCP is 9 bytes; Data Length is at ASF
		// header offset 7..8 (overall datagram offsets 11..12).
		var asfHeader [9]byte
		if _, err := io.ReadFull(d.r, asfHeader[:]); err != nil {
			return nil, mapStreamTruncation(err, "asf_header", 9)
		}
		dataLength := int(binary.BigEndian.Uint16(asfHeader[7:9]))
		if dataLength > d.cfg.MaxMessageSize {
			return nil, oversizedStreamError(dataLength, d.cfg.MaxMessageSize, "asf_data_length")
		}
		data := make([]byte, dataLength)
		if _, err := io.ReadFull(d.r, data); err != nil {
			return nil, mapStreamTruncation(err, "asf_data", dataLength)
		}
		buf := make([]byte, 0, 4+9+dataLength)
		buf = append(buf, rmcpHeader[:]...)
		buf = append(buf, asfHeader[:]...)
		buf = append(buf, data...)
		return Parse(buf, WithConfig(d.cfg))

	case ClassIPMI:
		// RMCP+ session header after RMCP is 12 bytes; Payload Length is at
		// session header offset 10..11 (overall offsets 14..15).
		var sessionHeader [SessionHeaderSize]byte
		if _, err := io.ReadFull(d.r, sessionHeader[:]); err != nil {
			return nil, mapStreamTruncation(err, "rmcp_plus_session_header", SessionHeaderSize)
		}
		payloadLength := int(binary.BigEndian.Uint16(sessionHeader[10:12]))
		if payloadLength > d.cfg.MaxMessageSize {
			return nil, oversizedStreamError(payloadLength, d.cfg.MaxMessageSize, "payload_length")
		}
		payload := make([]byte, payloadLength)
		if _, err := io.ReadFull(d.r, payload); err != nil {
			return nil, mapStreamTruncation(err, "rmcp_plus_payload", payloadLength)
		}
		buf := make([]byte, 0, FixedHeaderSize+payloadLength)
		buf = append(buf, rmcpHeader[:]...)
		buf = append(buf, sessionHeader[:]...)
		buf = append(buf, payload...)
		return Parse(buf, WithConfig(d.cfg))

	default:
		// OEM/unknown classes carry no length field the stream framer can
		// use; such messages are delivered as UDP datagrams via Parse.
		return nil, &ValidationError{
			Code:   CodeUnknownClass,
			Offset: 3,
			Field:  "message_class",
			Value:  uint64(classByte & ClassCodeMask),
			Detail: "StreamDecoder can frame ASF (6), RMCP+ (7) and RMCP ACK; use ParseDatagram for OEM/unknown class datagrams",
		}
	}
}

func mapStreamTruncation(err error, field string, expected int) error {
	if errors.Is(err, io.ErrUnexpectedEOF) || errors.Is(err, io.EOF) {
		return &ValidationError{
			Code:   CodeTruncated,
			Offset: -1,
			Field:  field,
			Limit:  uint64(expected),
			Detail: "stream ended before the complete field was read",
		}
	}
	return err
}

func oversizedStreamError(value, limit int, field string) error {
	return &ValidationError{
		Code:   CodeOversized,
		Offset: -1,
		Field:  field,
		Value:  uint64(value),
		Limit:  uint64(limit),
		Detail: "declared stream message length exceeds configured maximum",
	}
}

// StreamEncoder writes framed RMCP messages to an io.Writer.
type StreamEncoder struct {
	w io.Writer
}

// NewStreamEncoder creates a stream encoder.
func NewStreamEncoder(w io.Writer) *StreamEncoder {
	return &StreamEncoder{w: w}
}

// WritePacket writes one complete RMCP datagram byte slice.
func (e *StreamEncoder) WritePacket(packet []byte) (int, error) {
	if e == nil || e.w == nil {
		return 0, newError(CodeInvalidOption, -1, "writer", "nil StreamEncoder writer")
	}
	return e.w.Write(packet)
}

// WriteBuilder builds a packet with opts and writes it to the stream. It
// returns the built bytes (useful for logging/tests) and any write error.
func (e *StreamEncoder) WriteBuilder(b *Builder, opts ...Option) ([]byte, error) {
	raw, err := b.Build(opts...)
	if err != nil {
		return nil, err
	}
	if _, err := e.WritePacket(raw); err != nil {
		return raw, err
	}
	return raw, nil
}

// WriteMessage is a convenience function that builds b with opts and writes it
// to w.
func WriteMessage(w io.Writer, b *Builder, opts ...Option) ([]byte, error) {
	return NewStreamEncoder(w).WriteBuilder(b, opts...)
}
