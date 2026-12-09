package spicestream

import (
	"encoding/binary"
	"fmt"
	"io"
	"sync"
)

type Writer struct {
	writer io.Writer
	mu     sync.Mutex
}

func NewWriter(writer io.Writer) *Writer {
	return &Writer{writer: writer}
}

func (w *Writer) WriteFrame(frame *Frame) error {
	if w == nil || w.writer == nil {
		return frameError("write frame", ErrInvalidArgument)
	}
	w.mu.Lock()
	defer w.mu.Unlock()
	return WriteFrame(w.writer, frame)
}

func WriteFrame(writer io.Writer, frame *Frame) error {
	if writer == nil {
		return frameError("write frame", ErrInvalidArgument)
	}
	if err := ValidateFrame(frame); err != nil {
		return err
	}

	var header [FullHeaderSize]byte
	headerLength := frame.Format.HeaderSize()
	encodeHeader(header[:headerLength], frame.Header)

	if _, err := writer.Write(header[:headerLength]); err != nil {
		return fmt.Errorf("spicestream: write header: %w", err)
	}
	if len(frame.Body) > 0 {
		if _, err := writer.Write(frame.Body); err != nil {
			return fmt.Errorf("spicestream: write body: %w", err)
		}
	}
	return nil
}

func AppendFrame(dst []byte, frame Frame) ([]byte, error) {
	if err := ValidateFrame(&frame); err != nil {
		return dst, err
	}

	var header [FullHeaderSize]byte
	headerLength := frame.Format.HeaderSize()
	encodeHeader(header[:headerLength], frame.Header)

	dst = append(dst, header[:headerLength]...)
	dst = append(dst, frame.Body...)
	return dst, nil
}

func EncodeFrame(frame Frame) ([]byte, error) {
	return AppendFrame(nil, frame)
}

func AppendFullHeader(dst []byte, serial uint64, messageType uint16, size uint32, subListOffset uint32) []byte {
	var header [FullHeaderSize]byte
	binary.LittleEndian.PutUint64(header[0:8], serial)
	binary.LittleEndian.PutUint16(header[8:10], messageType)
	binary.LittleEndian.PutUint32(header[10:14], size)
	binary.LittleEndian.PutUint32(header[14:18], subListOffset)
	return append(dst, header[:]...)
}

func AppendMiniHeader(dst []byte, messageType uint16, size uint32) []byte {
	var header [MiniHeaderSize]byte
	binary.LittleEndian.PutUint16(header[0:2], messageType)
	binary.LittleEndian.PutUint32(header[2:6], size)
	return append(dst, header[:]...)
}

func ValidateFrame(frame *Frame) error {
	if frame == nil {
		return frameError("validate frame", ErrInvalidArgument)
	}
	if frame.Format != FormatFull && frame.Format != FormatMini {
		return fmt.Errorf("%w: format=%d", ErrUnsupportedFormat, frame.Format)
	}
	if uint64(len(frame.Body)) > uint64(HardMaxBodySize) {
		return frameBoundsError("validate frame body size", uint64(len(frame.Body)),
			uint64(len(frame.Body)), uint64(HardMaxBodySize), ErrFrameTooLarge)
	}
	if frame.Header.Size != 0 && frame.Header.Size != uint32(len(frame.Body)) {
		return fmt.Errorf("%w: header size=%d but body length=%d",
			ErrInvalidFrame, frame.Header.Size, len(frame.Body))
	}
	if frame.Type == 0 {
		return fmt.Errorf("%w: message type is zero", ErrMessageMismatch)
	}
	if frame.Format == FormatMini && (frame.Serial != 0 || frame.SubListOffset != 0) {
		return fmt.Errorf("%w: mini header cannot carry serial or sub-list", ErrInvalidFrame)
	}
	if frame.Format == FormatFull && frame.SubListOffset != 0 {
		if _, err := DecodeSubList(frame.Body, frame.SubListOffset); err != nil {
			return err
		}
	}
	return nil
}

func encodeHeader(dst []byte, header Header) {
	switch header.Format {
	case FormatFull:
		binary.LittleEndian.PutUint64(dst[0:8], header.Serial)
		binary.LittleEndian.PutUint16(dst[8:10], header.Type)
		binary.LittleEndian.PutUint32(dst[10:14], header.Size)
		binary.LittleEndian.PutUint32(dst[14:18], header.SubListOffset)
	case FormatMini:
		binary.LittleEndian.PutUint16(dst[0:2], header.Type)
		binary.LittleEndian.PutUint32(dst[2:6], header.Size)
	}
}
