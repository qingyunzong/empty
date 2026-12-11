package ccsds

import (
	"errors"
	"io"
)

// Stream combines a streaming Decoder and a bounded Reassembler.
//
// Call Next repeatedly to receive complete reassembled Messages. Incomplete
// segments are consumed internally. The same Stream can be driven by any
// io.Reader fragmentation pattern without changing the Message sequence.
//
// Stream is intended for one goroutine. Create a separate Stream per
// concurrent receive channel/goroutine to obtain race-free isolation.
type Stream struct {
	decoder     *Decoder
	reassembler *Reassembler
}

// NewStream creates a default strict decoding/reassembly stream.
func NewStream(r io.Reader) *Stream {
	return &Stream{
		decoder:     NewDecoder(r),
		reassembler: NewReassembler(),
	}
}

// NewStreamWithConfig creates a stream whose decoder and reassembler share cfg.
func NewStreamWithConfig(r io.Reader, cfg Config) (*Stream, error) {
	decoder, err := NewDecoderWithConfig(r, cfg)
	if err != nil {
		return nil, err
	}
	reassembler, err := NewReassemblerWithConfig(cfg)
	if err != nil {
		return nil, err
	}
	return &Stream{decoder: decoder, reassembler: reassembler}, nil
}

// Next returns the next reassembled message. At clean EOF it returns io.EOF.
func (s *Stream) Next() (*Message, error) {
	for {
		packet, err := s.decoder.Next()
		if err != nil {
			return nil, err
		}
		message, err := s.reassembler.Push(packet)
		if err != nil {
			return nil, err
		}
		if message != nil {
			return message, nil
		}
	}
}

// Decoder exposes the underlying raw packet decoder.
func (s *Stream) Decoder() *Decoder {
	return s.decoder
}

// Reassembler exposes the underlying APID reassembly state.
func (s *Stream) Reassembler() *Reassembler {
	return s.reassembler
}

// DecodeMessages reads and reassembles every message from r.
func DecodeMessages(r io.Reader) ([]*Message, error) {
	return DecodeMessagesWithConfig(r, DefaultConfig())
}

// DecodeMessagesWithConfig reads and reassembles every message using cfg.
func DecodeMessagesWithConfig(r io.Reader, cfg Config) ([]*Message, error) {
	stream, err := NewStreamWithConfig(r, cfg)
	if err != nil {
		return nil, err
	}
	var messages []*Message
	for {
		message, err := stream.Next()
		if errors.Is(err, io.EOF) {
			return messages, nil
		}
		if err != nil {
			return messages, err
		}
		messages = append(messages, message)
	}
}
