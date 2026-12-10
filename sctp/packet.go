package sctp

import "encoding/binary"

// CommonHeaderLength is the fixed size of the SCTP common header
// (RFC 4960 section 3.1): source port, destination port, verification tag
// and checksum.
const CommonHeaderLength = 12

// Header is the parsed 12-byte SCTP common header.
type Header struct {
	SourcePort      uint16
	DestinationPort uint16
	VerificationTag uint32
	Checksum        uint32
}

// DecodeConfig controls packet decoding. The zero value verifies CRC-32C and
// applies no size limit beyond integer bounds.
type DecodeConfig struct {
	// VerifyChecksum recomputes CRC-32C and rejects tampered packets.
	// Defaults to true when using DecodePacket.
	VerifyChecksum bool

	// MaxPacketSize rejects packets larger than the given number of bytes.
	// Zero disables the limit.
	MaxPacketSize int
}

// Packet is a decoded SCTP datagram. Chunk values are copied into storage
// owned by the Packet; Raw returns the owned encoded representation.
type Packet struct {
	Header Header
	Chunks []Chunk

	raw []byte
}

// Raw returns the encoded packet backing the Packet, including the stored
// checksum. The returned slice is owned by the Packet: callers must not mutate
// it while the Packet is in use.
func (p *Packet) Raw() []byte {
	return p.raw
}

// Chunk returns the chunk at index, or false when index is out of range.
func (p *Packet) Chunk(index int) (Chunk, bool) {
	if index < 0 || index >= len(p.Chunks) {
		return Chunk{}, false
	}
	return p.Chunks[index], true
}

// Marshal re-encodes the packet from its header and chunks and recomputes the
// CRC-32C checksum.
func (p *Packet) Marshal() (data []byte, err error) {
	defer recoverError(&err)
	return marshalPacket(p.Header, p.Chunks)
}

// DecodePacket decodes a full SCTP datagram with CRC-32C verification.
// Chunk values are copied, so later reuse of packet does not affect the
// result. The function is stateless and safe for concurrent callers.
func DecodePacket(packet []byte) (p *Packet, err error) {
	return DecodePacketConfig(packet, DecodeConfig{VerifyChecksum: true})
}

// DecodePacketConfig decodes a full SCTP datagram using the supplied
// configuration. All structural failures return sentinel errors; the function
// never panics on adversarial input.
func DecodePacketConfig(packet []byte, cfg DecodeConfig) (p *Packet, err error) {
	defer recoverError(&err)
	if len(packet) < CommonHeaderLength {
		return nil, ErrShortPacket
	}
	if cfg.MaxPacketSize > 0 && len(packet) > cfg.MaxPacketSize {
		return nil, ErrPacketTooLarge
	}
	if cfg.VerifyChecksum && binary.BigEndian.Uint32(packet[8:]) != recomputeChecksum(packet) {
		return nil, ErrChecksumMismatch
	}

	owned := make([]byte, len(packet))
	copy(owned, packet)

	decoded := &Packet{
		Header: Header{
			SourcePort:      binary.BigEndian.Uint16(owned[0:]),
			DestinationPort: binary.BigEndian.Uint16(owned[2:]),
			VerificationTag: binary.BigEndian.Uint32(owned[4:]),
			Checksum:        binary.BigEndian.Uint32(owned[8:]),
		},
		Chunks: make([]Chunk, 0, 4),
		raw:    owned,
	}
	err = iterateChunks(owned[CommonHeaderLength:], func(index int, chunk Chunk) error {
		decoded.Chunks = append(decoded.Chunks, chunk)
		return nil
	})
	if err != nil {
		return nil, err
	}
	return decoded, nil
}

// WalkPacket validates packet and invokes visit for every chunk without
// allocating a Packet or copying chunk values. It is the zero-allocation hot
// path for gateways that inspect and discard. Chunk values alias packet and
// must not be retained past the callback.
func WalkPacket(packet []byte, verifyChecksum bool, visit ChunkVisitor) (header Header, err error) {
	defer recoverError(&err)
	if len(packet) < CommonHeaderLength {
		return Header{}, ErrShortPacket
	}
	if verifyChecksum && binary.BigEndian.Uint32(packet[8:]) != recomputeChecksum(packet) {
		return Header{}, ErrChecksumMismatch
	}
	header = Header{
		SourcePort:      binary.BigEndian.Uint16(packet[0:]),
		DestinationPort: binary.BigEndian.Uint16(packet[2:]),
		VerificationTag: binary.BigEndian.Uint32(packet[4:]),
		Checksum:        binary.BigEndian.Uint32(packet[8:]),
	}
	err = iterateChunks(packet[CommonHeaderLength:], visit)
	return header, err
}

// MarshalPacket encodes header and chunks into a complete SCTP datagram with a
// correct CRC-32C checksum.
func MarshalPacket(header Header, chunks []Chunk) (data []byte, err error) {
	defer recoverError(&err)
	return marshalPacket(header, chunks)
}

func marshalPacket(header Header, chunks []Chunk) ([]byte, error) {
	size := CommonHeaderLength
	for _, chunk := range chunks {
		if len(chunk.Value) > 0xffff-chunkHeaderLength {
			return nil, ErrChunkValueTooLarge
		}
		size += chunk.PaddedLength()
	}
	data := make([]byte, CommonHeaderLength, size)
	var err error
	binary.BigEndian.PutUint16(data[0:], header.SourcePort)
	binary.BigEndian.PutUint16(data[2:], header.DestinationPort)
	binary.BigEndian.PutUint32(data[4:], header.VerificationTag)
	// Checksum field stays zero until CRC-32C is computed below.
	for _, chunk := range chunks {
		data, err = appendMarshal(data, chunk)
		if err != nil {
			return nil, err
		}
	}
	binary.BigEndian.PutUint32(data[8:], recomputeChecksum(data))
	return data, nil
}

// MarshalChunks encodes a standalone chunk stream (without the common header),
// retaining each chunk's RFC 4960 padding.
func MarshalChunks(chunks []Chunk) (data []byte, err error) {
	defer recoverError(&err)
	size := 0
	for _, chunk := range chunks {
		if len(chunk.Value) > 0xffff-chunkHeaderLength {
			return nil, ErrChunkValueTooLarge
		}
		size += chunk.PaddedLength()
	}
	data = make([]byte, 0, size)
	for _, chunk := range chunks {
		data, err = appendMarshal(data, chunk)
		if err != nil {
			return nil, err
		}
	}
	return data, nil
}
