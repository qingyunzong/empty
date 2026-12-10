package srtcodec

import (
	"encoding/binary"
	"errors"
	"strconv"
)

// Sentinel errors reported by the codec. All malformed-input failures wrap
// one of these so callers can use errors.Is.
var (
	// ErrTruncated means the input ends in the middle of a frame. It is only
	// observable when using DecodePacket/ParsePacket on a short buffer; a
	// stream Decoder with an unbounded reader simply waits for more bytes.
	ErrTruncated = errors.New("srtcodec: truncated packet")
	// ErrMalformed means a frame violates the SRT layout rules.
	ErrMalformed = errors.New("srtcodec: malformed packet")
	// ErrUnsupportedType means an unknown control type was encountered.
	ErrUnsupportedType = errors.New("srtcodec: unsupported control type")
	// ErrBufferLimit means a frame exceeds the configured decoder bound.
	ErrBufferLimit = errors.New("srtcodec: frame exceeds decoder buffer limit")
	// ErrBroken means the decoder previously rejected the stream and cannot
	// be used any more.
	ErrBroken = errors.New("srtcodec: decoder is in a broken state")
)

// FrameError locates a malformed or oversized frame within the byte stream.
type FrameError struct {
	Op   string // Failing operation, e.g. "decode".
	Err  error  // Underlying cause (one of the package sentinel errors).
	At   int64  // Stream offset of the frame's length-prefix start.
	Size int    // Declared frame size when known, otherwise -1.
}

func (e *FrameError) Error() string {
	if e.Size >= 0 {
		return "srtcodec: " + e.Op + " at stream offset " +
			strconv.FormatInt(e.At, 10) + " (frame size " + strconv.Itoa(e.Size) + "): " + e.Err.Error()
	}
	return "srtcodec: " + e.Op + " at stream offset " +
		strconv.FormatInt(e.At, 10) + ": " + e.Err.Error()
}

func (e *FrameError) Unwrap() error { return e.Err }

// AppendFrame appends a 4-byte big-endian length prefix followed by packet
// to dst and returns the extended buffer. It is the streaming counterpart
// of AppendEncode.
func AppendFrame(dst, packet []byte) []byte {
	var prefix [LengthFieldSize]byte
	binary.BigEndian.PutUint32(prefix[:], uint32(len(packet)))
	dst = append(dst, prefix[:]...)
	return append(dst, packet...)
}

// Frame wraps an encoded SRT packet with its 4-byte big-endian length
// prefix.
func Frame(packet []byte) []byte {
	return AppendFrame(nil, packet)
}
