package ccsds

import (
	"errors"
	"fmt"
	"io"
)

// Decoder reads a concatenated CCSDS Space Packet byte stream.
//
// A Decoder is stream-fragmentation agnostic: the underlying io.Reader may
// return the whole stream, arbitrary chunks, or one byte per Read. Decoder
// is not safe for concurrent Next calls on the same instance.
type Decoder struct {
	r   io.Reader
	cfg Config
}

// NewDecoder creates a strict decoder using DefaultConfig.
func NewDecoder(r io.Reader) *Decoder {
	return &Decoder{r: r, cfg: DefaultConfig()}
}

// NewDecoderWithConfig creates a decoder with validated options.
func NewDecoderWithConfig(r io.Reader, cfg Config) (*Decoder, error) {
	normalized, err := cfg.normalized()
	if err != nil {
		return nil, err
	}
	if r == nil {
		return nil, fmt.Errorf("%w: nil reader", ErrInvalidConfig)
	}
	return &Decoder{r: r, cfg: normalized}, nil
}

// Config returns the normalized configuration in use.
func (d *Decoder) Config() Config {
	return d.cfg
}

// Next returns the next complete packet. At a clean stream boundary it
// returns io.EOF. Truncated or invalid frames return a *ProtocolError or an
// error wrapping one of the package sentinels.
//
// For a structurally framed but policy-invalid header, Next consumes the
// declared data field so the following Next call can continue at the next
// packet boundary. A truncated payload cannot be resynchronized from an
// unframed reader and is reported as ErrTruncated.
func (d *Decoder) Next() (*Packet, error) {
	var headerBytes [PrimaryHeaderSize]byte
	headerCount, err := io.ReadFull(d.r, headerBytes[:])
	if err != nil {
		if errors.Is(err, io.EOF) && headerCount == 0 {
			return nil, io.EOF
		}
		return nil, fmt.Errorf("%w: read primary header after %d octet(s): %v",
			ErrTruncated, headerCount, err)
	}

	header, err := UnmarshalHeader(headerBytes[:])
	if err != nil {
		return nil, err
	}
	if validationErr := header.Validate(d.cfg); validationErr != nil {
		d.discardDeclaredData(header)
		return nil, validationErr
	}

	data := make([]byte, header.DataFieldSize())
	if _, err := io.ReadFull(d.r, data); err != nil {
		return nil, fmt.Errorf("%w: APID=%d sequence=%d declared %d data octet(s): %v",
			ErrTruncated, header.APID, header.SequenceCount, header.DataFieldSize(), err)
	}

	return &Packet{Header: header, Data: data}, nil
}

// Decode is an alias for Next for callers that prefer Decode terminology.
func (d *Decoder) Decode() (*Packet, error) {
	return d.Next()
}

func (d *Decoder) discardDeclaredData(header Header) {
	_, _ = io.CopyN(io.Discard, d.r, int64(header.DataFieldSize()))
}

// DecodeAll reads every packet from r using the default strict configuration.
// The returned slice contains packets decoded before the first error.
func DecodeAll(r io.Reader) ([]*Packet, error) {
	return DecodeAllWithConfig(r, DefaultConfig())
}

// DecodeAllWithConfig reads every packet using cfg.
func DecodeAllWithConfig(r io.Reader, cfg Config) ([]*Packet, error) {
	decoder, err := NewDecoderWithConfig(r, cfg)
	if err != nil {
		return nil, err
	}
	var packets []*Packet
	for {
		packet, err := decoder.Next()
		if errors.Is(err, io.EOF) {
			return packets, nil
		}
		if err != nil {
			return packets, err
		}
		packets = append(packets, packet)
	}
}
