package boltcodec

import (
	"encoding/binary"
	"hash/crc32"
	"io"
)

type FrameEncoder struct {
	w   io.Writer
	max int
}

// NewFrameEncoder creates a streaming frame writer with bounded frame size.
func NewFrameEncoder(w io.Writer, opts ...Option) (*FrameEncoder, error) {
	c, err := applyOptions(opts...)
	if err != nil {
		return nil, err
	}
	return &FrameEncoder{w: w, max: c.maxFrameSize}, nil
}

// WriteFrame validates, encodes, and writes one complete frame.
func (e *FrameEncoder) WriteFrame(frame *Frame) error {
	encoded, err := AppendFrame(nil, frame, WithMaxFrameSize(e.max))
	if err != nil {
		return err
	}
	return writeFull(e.w, encoded)
}

// MarshalFrame validates and encodes one frame into a new byte slice.
func MarshalFrame(frame *Frame, opts ...Option) ([]byte, error) {
	return AppendFrame(nil, frame, opts...)
}

// AppendFrame validates and appends one encoded frame to dst. A CRC32 trailer,
// when enabled, is calculated only over the bytes of that appended frame.
func AppendFrame(dst []byte, frame *Frame, opts ...Option) ([]byte, error) {
	c, err := applyOptions(opts...)
	if err != nil {
		return nil, err
	}
	if frame == nil {
		return nil, ErrInvalidFrame
	}
	if err := validateFrame(frame); err != nil {
		return nil, err
	}

	protocolSwitch := frame.ProtocolSwitch
	hasCRC := frame.HasCRC || frame.Version == ProtocolV2 && protocolSwitch&CRC32SwitchFlag != 0
	if frame.Version == ProtocolV2 {
		if hasCRC {
			protocolSwitch |= CRC32SwitchFlag
		} else {
			protocolSwitch &^= CRC32SwitchFlag
		}
	}

	classLength := uint16(len(frame.ClassName))
	headerLength := uint16(len(frame.Header))
	contentLength := uint32(len(frame.Content))
	payloadLength := uint64(classLength) + uint64(headerLength) + uint64(contentLength)
	fixedHeaderLength := fixedHeaderLength(frame)
	crcLength := uint64(0)
	if hasCRC {
		crcLength = 4
	}
	totalLength := uint64(fixedHeaderLength) + payloadLength + crcLength
	if totalLength > uint64(c.maxFrameSize) {
		return nil, ErrFrameTooLarge
	}

	b := dst
	frameStart := len(b)
	b = append(b, ProtocolCodeBolt, frame.Version, frame.Type)
	if frame.Version == ProtocolV1 {
		b = append(b, byte(frame.CommandCode))
	} else {
		b = binary.BigEndian.AppendUint16(b, frame.CommandCode)
	}
	b = binary.BigEndian.AppendUint32(b, frame.RequestID)

	if frame.IsRequest() {
		if frame.Version == ProtocolV2 {
			b = append(b, protocolSwitch)
			b = binary.BigEndian.AppendUint32(b, frame.Timeout)
		} else {
			b = binary.BigEndian.AppendUint32(b, frame.Timeout)
		}
		b = binary.BigEndian.AppendUint16(b, classLength)
		b = binary.BigEndian.AppendUint16(b, headerLength)
		b = binary.BigEndian.AppendUint32(b, contentLength)
	} else {
		if frame.Version == ProtocolV2 {
			b = binary.BigEndian.AppendUint16(b, frame.ResponseStatus)
			b = append(b, protocolSwitch)
		} else {
			b = binary.BigEndian.AppendUint16(b, frame.ResponseStatus)
		}
		b = binary.BigEndian.AppendUint16(b, headerLength)
		b = binary.BigEndian.AppendUint32(b, contentLength)
	}

	if frame.IsRequest() {
		b = append(b, frame.ClassName...)
	}
	b = append(b, frame.Header...)
	b = append(b, frame.Content...)

	if hasCRC {
		b = binary.BigEndian.AppendUint32(b, crc32.ChecksumIEEE(b[frameStart:]))
	}
	return b, nil
}

func validateFrame(frame *Frame) error {
	if frame.Version != ProtocolV1 && frame.Version != ProtocolV2 {
		return ErrInvalidProtocol
	}
	if frame.Type != TypeRequest && frame.Type != TypeResponse {
		return ErrInvalidFrameType
	}
	if frame.Version == ProtocolV1 && frame.CommandCode > 255 {
		return ErrInvalidCommandCode
	}
	if frame.IsResponse() && len(frame.ClassName) != 0 {
		return ErrInvalidLength
	}
	if len(frame.ClassName) > 65535 || len(frame.Header) > 65535 || uint64(len(frame.Content)) > uint64(^uint32(0)) {
		return ErrInvalidLength
	}
	if frame.Version == ProtocolV1 && (frame.HasCRC || frame.ProtocolSwitch != 0) {
		return ErrCRCNotSupported
	}

	payloadLength := uint64(len(frame.ClassName)) + uint64(len(frame.Header)) + uint64(len(frame.Content))
	totalLength := uint64(fixedHeaderLength(frame)) + payloadLength
	if frame.Version == ProtocolV2 && (frame.HasCRC || frame.ProtocolSwitch&CRC32SwitchFlag != 0) {
		totalLength += 4
	}
	if totalLength < payloadLength {
		return ErrInvalidLength
	}
	return nil
}

func fixedHeaderLength(frame *Frame) int {
	if frame.Version == ProtocolV1 {
		if frame.IsRequest() {
			return v1RequestHeaderLength
		}
		return v1ResponseHeaderLength
	}
	if frame.IsRequest() {
		return v2RequestHeaderLength
	}
	return v2ResponseHeaderLength
}

func writeFull(w io.Writer, p []byte) error {
	for len(p) > 0 {
		n, err := w.Write(p)
		if n > 0 {
			p = p[n:]
		}
		if err != nil {
			return err
		}
		if n == 0 {
			return io.ErrShortWrite
		}
	}
	return nil
}
