package openvpn

import (
	"bytes"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
)

type Decoder struct {
	reader       io.Reader
	maxInnerSize int
	prefix       [LengthPrefixSize]byte
}

func NewDecoder(reader io.Reader) *Decoder {
	return &Decoder{reader: reader, maxInnerSize: MaxTCPPayload}
}

func NewDecoderWithLimit(reader io.Reader, maxInnerSize int) (*Decoder, error) {
	if maxInnerSize < 1 || maxInnerSize > MaxTCPPayload {
		return nil, fmt.Errorf("%w: max inner size %d", ErrFrameTooLarge, maxInnerSize)
	}
	return &Decoder{reader: reader, maxInnerSize: maxInnerSize}, nil
}

type StreamDecoder = Decoder

func NewStreamDecoder(reader io.Reader) *Decoder {
	return NewDecoder(reader)
}

func (d *Decoder) Next() (*Frame, error) {
	frame := &Frame{}
	if err := d.DecodeInto(frame); err != nil {
		return nil, err
	}
	return frame, nil
}

func (d *Decoder) DecodeInto(frame *Frame) error {
	if frame == nil {
		return ErrNilFrame
	}
	if _, err := io.ReadFull(d.reader, d.prefix[:]); err != nil {
		if errors.Is(err, io.EOF) {
			return io.EOF
		}
		return err
	}

	innerLength := int(binary.BigEndian.Uint16(d.prefix[:]))
	if innerLength > d.maxInnerSize {
		return fmt.Errorf("%w: declared inner length %d", ErrFrameTooLarge, innerLength)
	}

	if cap(frame.Raw) < innerLength {
		frame.Raw = make([]byte, innerLength)
	}
	raw := frame.Raw[:innerLength]
	if _, err := io.ReadFull(d.reader, raw); err != nil {
		return err
	}
	return ParseFrameInto(raw, frame)
}

func (d *Decoder) Decode() (*Frame, error) {
	return d.Next()
}

type Encoder struct {
	writer io.Writer
}

func NewEncoder(writer io.Writer) *Encoder {
	return &Encoder{writer: writer}
}

func (e *Encoder) Encode(frame *Frame) error {
	wire, err := EncodeFrame(frame)
	if err != nil {
		return err
	}
	return writeFull(e.writer, wire)
}

func (e *Encoder) WriteFrame(frame *Frame) error {
	return e.Encode(frame)
}

func (e *Encoder) EncodeInner(inner []byte) error {
	wire, err := AppendTCPBytes(nil, inner)
	if err != nil {
		return err
	}
	return writeFull(e.writer, wire)
}

func writeFull(writer io.Writer, payload []byte) error {
	for len(payload) > 0 {
		written, err := writer.Write(payload)
		if err != nil {
			return err
		}
		if written <= 0 {
			return io.ErrShortWrite
		}
		if written > len(payload) {
			return io.ErrShortWrite
		}
		payload = payload[written:]
	}
	return nil
}

type FrameHandler func(*Frame) error

type StreamParser struct {
	buf          []byte
	maxInnerSize int
}

func NewStreamParser() *StreamParser {
	return &StreamParser{maxInnerSize: MaxTCPPayload}
}

func NewStreamParserWithLimit(maxInnerSize int) (*StreamParser, error) {
	if maxInnerSize < 1 || maxInnerSize > MaxTCPPayload {
		return nil, fmt.Errorf("%w: max inner size %d", ErrFrameTooLarge, maxInnerSize)
	}
	return &StreamParser{maxInnerSize: maxInnerSize}, nil
}

func (p *StreamParser) Feed(chunk []byte, handle FrameHandler) error {
	if len(chunk) == 0 {
		return nil
	}
	p.buf = append(p.buf, chunk...)

	for len(p.buf) >= LengthPrefixSize {
		innerLength := int(binary.BigEndian.Uint16(p.buf[:LengthPrefixSize]))
		if innerLength > p.maxInnerSize {
			return fmt.Errorf("%w: declared inner length %d", ErrFrameTooLarge, innerLength)
		}

		frameLength := LengthPrefixSize + innerLength
		if len(p.buf) < frameLength {
			return nil
		}

		raw := p.buf[LengthPrefixSize:frameLength]
		frame, err := ParseFrame(raw)
		if err != nil {
			return err
		}
		if handle != nil {
			if err := handle(frame); err != nil {
				return err
			}
		}
		p.buf = p.buf[frameLength:]
	}
	return nil
}

func (p *StreamParser) Buffered() int {
	return len(p.buf)
}

func (p *StreamParser) Reset() {
	p.buf = p.buf[:0]
}

func DecodeAll(reader io.Reader) ([]*Frame, error) {
	decoder := NewDecoder(reader)
	var frames []*Frame
	for {
		frame, err := decoder.Next()
		if errors.Is(err, io.EOF) {
			return frames, nil
		}
		if err != nil {
			return frames, err
		}
		frames = append(frames, frame)
	}
}

func DecodeChunks(chunks [][]byte) ([]*Frame, error) {
	parser := NewStreamParser()
	frames := make([]*Frame, 0, len(chunks))
	for _, chunk := range chunks {
		err := parser.Feed(chunk, func(frame *Frame) error {
			frames = append(frames, frame)
			return nil
		})
		if err != nil {
			return frames, err
		}
	}
	return frames, nil
}

func DecodeTCPStream(stream []byte) ([]*Frame, error) {
	return DecodeAll(bytes.NewReader(stream))
}
