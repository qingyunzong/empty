package eigrp

import (
	"encoding/binary"
	"math/rand"
)

// rawHeader encodes a 20-byte EIGRP header with a zero checksum slot.
func rawHeader(version, opcode uint8, flags uint16, seq, ack, asn uint32) []byte {
	h := make([]byte, HeaderLen)
	h[0] = version
	h[1] = opcode
	binary.BigEndian.PutUint16(h[4:6], flags)
	binary.BigEndian.PutUint32(h[6:10], seq)
	binary.BigEndian.PutUint32(h[10:14], ack)
	binary.BigEndian.PutUint32(h[14:18], asn)
	return h
}

// rawTLV wraps a body with a type/length header.
func rawTLV(tlvType uint16, body []byte) []byte {
	out := make([]byte, 4, 4+len(body))
	binary.BigEndian.PutUint16(out[0:2], tlvType)
	binary.BigEndian.PutUint16(out[2:4], uint16(len(body)+4))
	return append(out, body...)
}

// withChecksum writes the EIGRP checksum into a fully encoded frame.
func withChecksum(frame []byte) []byte {
	binary.BigEndian.PutUint16(frame[2:4], checksum(frame))
	return frame
}

// validParametersFrame builds a classic Hello carrying a Parameters TLV.
func validParametersFrame(seq uint32) []byte {
	body := make([]byte, 22)
	body[0], body[1] = 12, 4
	body[2], body[3] = 2, 0
	binary.BigEndian.PutUint32(body[4:8], 99)
	body[12], body[13], body[14] = 1, 0, 1
	binary.BigEndian.PutUint16(body[18:20], 15)
	binary.BigEndian.PutUint16(body[20:22], 5)
	frame := rawHeader(2, OpcodeHello, 0, seq, 0, 65001)
	frame = append(frame, rawTLV(TLVParameters, body)...)
	return withChecksum(frame)
}

// validSoftwareFrame builds a frame carrying a Software Version TLV.
func validSoftwareFrame(seq uint32) []byte {
	body := []byte{15, 6, 2, 0, 0}
	frame := rawHeader(2, OpcodeHello, FlagInit, seq, 7, 65002)
	frame = append(frame, rawTLV(TLVSoftwareVersion, body)...)
	return withChecksum(frame)
}

// validIPv4InternalFrame builds an Update with one IPv4 internal route.
func validIPv4InternalFrame(seq uint32) []byte {
	body := make([]byte, 0, 29)
	body = append(body, 10, 0, 0, 1)   // next hop
	body = append(body, 192, 0, 2, 10) // originating router
	body = append(body, be(100)...)    // AS number
	body = append(body, be(2048)...)   // feasible distance
	body = append(body, be(512)...)    // reported distance
	body = append(body, 0)             // reserved flags
	body = append(body, 24)            // prefix length /24
	body = append(body, 198, 51, 100)  // destination prefix (3 bytes)

	frame := rawHeader(2, OpcodeUpdate, 0, seq, 0, 65010)
	frame = append(frame, rawTLV(TLVIPv4InternalRoutes, body)...)
	return withChecksum(frame)
}

// validIPv4ExternalFrame builds an Update with one IPv4 external route,
// using the 24-byte external block including the attribute id.
func validIPv4ExternalFrame(seq uint32) []byte {
	body := make([]byte, 0, 37)
	body = append(body, 10, 1, 1, 1)
	body = append(body, 172, 16, 0, 2)
	body = append(body, be(65010)...)
	body = append(body, be(4096)...)
	body = append(body, be(1024)...)
	body = append(body, 0)
	body = append(body, 30) // /30
	body = append(body, 203, 0, 113, 252)
	body = append(body, be(1)...)     // router id
	body = append(body, be(64512)...) // external AS
	body = append(body, be(777)...)   // external tag
	body = append(body, be(9001)...)  // external metric
	body = append(body, 0, 0, 2, 0)   // reserved/protocol/flags
	body = append(body, be(4242)...)  // external attribute id

	frame := rawHeader(2, OpcodeUpdate, 0, seq, 0, 65011)
	frame = append(frame, rawTLV(TLVIPv4ExternalRoutes, body)...)
	return withChecksum(frame)
}

// validIPv6InternalFrame builds an Update with one IPv6 internal route.
func validIPv6InternalFrame(seq uint32) []byte {
	body := make([]byte, 0, 52)
	body = append(body,
		0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
		0, 0, 0, 0, 0, 0, 0, 1) // next hop
	body = append(body, 10, 20, 30, 40) // originating router
	body = append(body, be(65020)...)
	body = append(body, be(8192)...)
	body = append(body, be(2048)...)
	body = append(body, 0)
	body = append(body, 64) // /64
	body = append(body,
		0x20, 0x01, 0x0d, 0xb8, 0x00, 0x01, 0, 0) // 8 prefix bytes

	frame := rawHeader(2, OpcodeUpdate, 0, seq, 0, 65020)
	frame = append(frame, rawTLV(TLVIPv6InternalRoutes, body)...)
	return withChecksum(frame)
}

// validIPv6ExternalFrame builds an Update with a legacy 20-byte-block
// IPv6 external route.
func validIPv6ExternalFrame(seq uint32) []byte {
	body := make([]byte, 0, 72)
	body = append(body, make([]byte, 16)...) // zero next hop
	body = append(body, 172, 16, 1, 1)
	body = append(body, be(65030)...)
	body = append(body, be(16384)...)
	body = append(body, be(4096)...)
	body = append(body, 0)
	body = append(body, 128) // /128
	body = append(body,
		0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
		0, 0, 0, 0, 0, 0, 0, 1)
	body = append(body, be(99)...)    // router id
	body = append(body, be(65031)...) // external AS
	body = append(body, be(33)...)    // tag
	body = append(body, be(70000)...) // metric
	body = append(body, 0, 0, 3, 1)   // reserved/protocol/flags

	frame := rawHeader(2, OpcodeUpdate, 0, seq, 0, 65030)
	frame = append(frame, rawTLV(TLVIPv6ExternalRoutes, body)...)
	return withChecksum(frame)
}

// validStream returns a deterministic mixed sequence of valid frames.
func validStream() [][]byte {
	return [][]byte{
		validParametersFrame(1),
		validSoftwareFrame(2),
		validIPv4InternalFrame(3),
		validIPv4ExternalFrame(4),
		validIPv6InternalFrame(5),
		validIPv6ExternalFrame(6),
	}
}

// be encodes a uint32 big-endian.
func be(v uint32) []byte {
	b := make([]byte, 4)
	binary.BigEndian.PutUint32(b, v)
	return b
}

// fragmentedFeeders returns three equivalent byte-feeding strategies:
// whole frames, fixed/random chunks, and one byte at a time.
func fragmentedFeeders(rng *rand.Rand, stream []byte) [][][]byte {
	whole := chunks(stream, len(stream))

	random := make([][]byte, 0)
	for i := 0; i < len(stream); {
		n := 1 + rng.Intn(7)
		if i+n > len(stream) {
			n = len(stream) - i
		}
		random = append(random, stream[i:i+n])
		i += n
	}

	bytewise := make([][]byte, len(stream))
	for i := range stream {
		bytewise[i] = stream[i : i+1]
	}
	return [][][]byte{whole, random, bytewise}
}

func chunks(b []byte, size int) [][]byte {
	if size <= 0 {
		size = len(b)
	}
	var out [][]byte
	for i := 0; i < len(b); i += size {
		end := i + size
		if end > len(b) {
			end = len(b)
		}
		out = append(out, b[i:end])
	}
	return out
}
