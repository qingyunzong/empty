package mpegts

import "io"

// Encoder writes encoded 188-byte packets to an io.Writer.
type Encoder struct {
	writer io.Writer
	buffer [PacketSize]byte
}

// NewEncoder creates a streaming packet encoder.
func NewEncoder(writer io.Writer) *Encoder {
	return &Encoder{writer: writer}
}

// WritePacket encodes and writes one packet.
func (e *Encoder) WritePacket(packet *Packet) error {
	encoded, err := packet.Encode(e.buffer[:])
	if err != nil {
		return err
	}
	for len(encoded) > 0 {
		n, err := e.writer.Write(encoded)
		if err != nil {
			return err
		}
		if n <= 0 {
			return io.ErrShortWrite
		}
		if n > len(encoded) {
			n = len(encoded)
		}
		encoded = encoded[n:]
	}
	return nil
}
