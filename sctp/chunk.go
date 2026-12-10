package sctp

import (
	"encoding/binary"
)

// Chunk type values defined by RFC 4960 and the chunk-type extensions used by
// SCTP in production deployments.
const (
	ChunkPayloadData      ChunkType = 0   // RFC 4960 DATA
	ChunkInit             ChunkType = 1   // INIT
	ChunkInitAck          ChunkType = 2   // INIT ACK
	ChunkSack             ChunkType = 3   // SELECTIVE ACK
	ChunkHeartbeat        ChunkType = 4   // HEARTBEAT
	ChunkHeartbeatAck     ChunkType = 5   // HEARTBEAT ACK
	ChunkAbort            ChunkType = 6   // ABORT
	ChunkShutdown         ChunkType = 7   // SHUTDOWN
	ChunkShutdownAck      ChunkType = 8   // SHUTDOWN ACK
	ChunkError            ChunkType = 9   // ERROR
	ChunkCookieEcho       ChunkType = 10  // COOKIE ECHO
	ChunkCookieAck        ChunkType = 11  // COOKIE ACK
	ChunkECNE             ChunkType = 12  // RFC 4960 ECNE
	ChunkCWR              ChunkType = 13  // RFC 4960 CWR
	ChunkShutdownComplete ChunkType = 14  // SHUTDOWN COMPLETE
	ChunkReConfig         ChunkType = 130 // RFC 6525
	ChunkPad              ChunkType = 132 // RFC 4820
	ChunkIData            ChunkType = 64  // RFC 8260
	ChunkASconf           ChunkType = 193 // RFC 5061
	ChunkASconfAck        ChunkType = 128 // RFC 5061
)

const (
	chunkHeaderLength = 4
	chunkAlignment    = 4
)

// ChunkType identifies an SCTP chunk.
type ChunkType uint8

// String returns the symbolic name for registered chunk types and a numeric
// fallback for unknown/reserved values.
func (t ChunkType) String() string {
	switch t {
	case ChunkPayloadData:
		return "DATA"
	case ChunkInit:
		return "INIT"
	case ChunkInitAck:
		return "INIT_ACK"
	case ChunkSack:
		return "SACK"
	case ChunkHeartbeat:
		return "HEARTBEAT"
	case ChunkHeartbeatAck:
		return "HEARTBEAT_ACK"
	case ChunkAbort:
		return "ABORT"
	case ChunkShutdown:
		return "SHUTDOWN"
	case ChunkShutdownAck:
		return "SHUTDOWN_ACK"
	case ChunkError:
		return "ERROR"
	case ChunkCookieEcho:
		return "COOKIE_ECHO"
	case ChunkCookieAck:
		return "COOKIE_ACK"
	case ChunkECNE:
		return "ECNE"
	case ChunkCWR:
		return "CWR"
	case ChunkShutdownComplete:
		return "SHUTDOWN_COMPLETE"
	case ChunkIData:
		return "I-DATA"
	case ChunkASconfAck:
		return "ASCONF_ACK"
	case ChunkReConfig:
		return "RE_CONFIG"
	case ChunkPad:
		return "PAD"
	case ChunkASconf:
		return "ASCONF"
	default:
		return "UNKNOWN(" + uitoa(uint(t)) + ")"
	}
}

// Chunk is one SCTP chunk. Value holds the chunk value only (the four-byte
// chunk header is excluded); chunks produced by the decoders own their Value
// backing array, while chunks handed to visitors alias the caller's buffer.
type Chunk struct {
	Type  ChunkType
	Flags uint8
	Value []byte
}

// Length returns the encoded chunk length including the four-byte header.
func (c Chunk) Length() int {
	return chunkHeaderLength + len(c.Value)
}

// PaddedLength returns the chunk length rounded up to the next four-byte
// boundary as required by RFC 4960 section 3.2.
func (c Chunk) PaddedLength() int {
	return (c.Length() + chunkAlignment - 1) &^ (chunkAlignment - 1)
}

// Marshal encodes the chunk including its RFC 4960 padding. It never returns
// a panic: oversized values are rejected with ErrChunkValueTooLarge.
func (c Chunk) Marshal() (data []byte, err error) {
	defer recoverError(&err)
	if len(c.Value) > 0xffff-chunkHeaderLength {
		return nil, ErrChunkValueTooLarge
	}
	padded := c.PaddedLength()
	data = make([]byte, 0, padded)
	data, err = appendMarshal(data, c)
	if err != nil {
		return nil, err
	}
	return data, nil
}

// appendMarshal writes the chunk header, value and zero padding into dst and
// returns the extended slice.
func appendMarshal(dst []byte, c Chunk) ([]byte, error) {
	length := c.Length()
	if length > 0xffff {
		return dst, ErrChunkValueTooLarge
	}
	start := len(dst)
	dst = append(dst, byte(c.Type), c.Flags, 0, 0)
	binary.BigEndian.PutUint16(dst[start+2:], uint16(length))
	dst = append(dst, c.Value...)
	for len(dst)-start < c.PaddedLength() {
		dst = append(dst, 0)
	}
	return dst, nil
}

// NewChunk constructs a chunk from a type, flags and value. The value slice is
// retained rather than copied; copy it first if the caller keeps mutating it.
func NewChunk(t ChunkType, flags uint8, value []byte) Chunk {
	return Chunk{Type: t, Flags: flags, Value: value}
}

// ChunkVisitor receives chunks discovered while walking a chunk stream.
// Returning an error aborts the walk and propagates the error to the caller.
type ChunkVisitor func(index int, chunk Chunk) error

// IterateChunks walks an SCTP chunk stream (the bytes following the common
// header, or the value of a container chunk). It validates every chunk length
// and every four-byte padding boundary before invoking visit. Chunk values
// alias body and remain valid only for the duration of the callback.
//
// A nil visitor is rejected. Malformed streams return the matching sentinel
// error and never panic.
func IterateChunks(body []byte, visit ChunkVisitor) (err error) {
	defer recoverError(&err)
	return iterateChunks(body, visit)
}

func iterateChunks(body []byte, visit ChunkVisitor) error {
	if visit == nil {
		return errNilVisitor
	}
	offset := 0
	for index := 0; offset < len(body); index++ {
		if len(body)-offset < chunkHeaderLength {
			return ErrTruncatedChunk
		}
		chunkType := ChunkType(body[offset])
		flags := body[offset+1]
		length := int(binary.BigEndian.Uint16(body[offset+2:]))
		if length < chunkHeaderLength {
			return ErrChunkLengthTooSmall
		}
		remaining := len(body) - offset
		if length > remaining {
			return ErrChunkLengthOverflow
		}
		valueStart := offset + chunkHeaderLength
		chunk := Chunk{
			Type:  chunkType,
			Flags: flags,
			Value: body[valueStart : offset+length],
		}
		if err := visit(index, chunk); err != nil {
			return err
		}
		padded := (length + chunkAlignment - 1) &^ (chunkAlignment - 1)
		if padded > remaining {
			return ErrChunkPaddingOverflow
		}
		offset += padded
	}
	return nil
}

// uitoa is a tiny allocation-free uint formatting helper for ChunkType.String.
func uitoa(v uint) string {
	if v == 0 {
		return "0"
	}
	var buf [3]byte
	i := len(buf)
	for v > 0 {
		i--
		buf[i] = byte('0' + v%10)
		v /= 10
	}
	return string(buf[i:])
}
