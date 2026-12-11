package ccsds

import (
	"fmt"
	"io"
)

// Encoder writes CCSDS Space Packets to an io.Writer.
type Encoder struct {
	w   io.Writer
	cfg Config
}

// NewEncoder creates an encoder using DefaultConfig.
func NewEncoder(w io.Writer) *Encoder {
	return &Encoder{w: w, cfg: DefaultConfig()}
}

// NewEncoderWithConfig creates an encoder with validated options.
func NewEncoderWithConfig(w io.Writer, cfg Config) (*Encoder, error) {
	normalized, err := cfg.normalized()
	if err != nil {
		return nil, err
	}
	if w == nil {
		return nil, fmt.Errorf("%w: nil writer", ErrInvalidConfig)
	}
	return &Encoder{w: w, cfg: normalized}, nil
}

// Encode validates packet and writes its six-byte header followed by data.
func (e *Encoder) Encode(packet *Packet) error {
	if packet == nil {
		return ErrNilPacket
	}
	if err := packet.Validate(e.cfg); err != nil {
		return err
	}

	var headerBytes [PrimaryHeaderSize]byte
	if err := MarshalHeader(packet.Header, headerBytes[:]); err != nil {
		return err
	}
	if err := writeFull(e.w, headerBytes[:]); err != nil {
		return fmt.Errorf("ccsds: write primary header: %w", err)
	}
	if err := writeFull(e.w, packet.Data); err != nil {
		return fmt.Errorf("ccsds: write packet data: %w", err)
	}
	return nil
}

// EncodeAll writes all packets in order.
func (e *Encoder) EncodeAll(packets []*Packet) error {
	for _, packet := range packets {
		if err := e.Encode(packet); err != nil {
			return err
		}
	}
	return nil
}

// EncodePacket is a convenience function that returns the wire bytes.
func EncodePacket(packet *Packet) ([]byte, error) {
	return packet.MarshalBinary()
}

func writeFull(w io.Writer, data []byte) error {
	for len(data) > 0 {
		n, err := w.Write(data)
		if err != nil {
			return err
		}
		if n <= 0 {
			return io.ErrShortWrite
		}
		if n > len(data) {
			return fmt.Errorf("ccsds: writer returned %d bytes for %d-byte payload", n, len(data))
		}
		data = data[n:]
	}
	return nil
}
