package cops

import (
	"encoding/binary"
	"fmt"
)

// Decoder incrementally parses one ordered COPS byte stream.
type Decoder struct {
	pending        []byte
	header         Header
	frameLength    int
	pendingMessage *Message
	pendingErr     error
}

// NewDecoder returns an empty stream decoder.
func NewDecoder() *Decoder {
	return &Decoder{}
}

// Reset discards all buffered bytes and pending decoder results.
func (d *Decoder) Reset() {
	d.pending = nil
	d.header = Header{}
	d.frameLength = 0
	d.pendingMessage = nil
	d.pendingErr = nil
}

// Write accepts a prefix of the byte stream and consumes at most one frame.
func (d *Decoder) Write(p []byte) (int, error) {
	if d.pendingMessage != nil || d.pendingErr != nil {
		return 0, ErrFrameNotDrained
	}

	consumed := 0
	for len(p) > 0 {
		if d.frameLength == 0 {
			need := headerSize - len(d.pending)
			if need > len(p) {
				need = len(p)
			}
			d.pending = append(d.pending, p[:need]...)
			consumed += need
			p = p[need:]
			if len(d.pending) < headerSize {
				return consumed, nil
			}

			header, err := decodeHeader(d.pending)
			if err != nil {
				d.pending = nil
				d.pendingErr = err
				return consumed, err
			}
			d.header = header
			d.frameLength = int(header.Length)
			if d.frameLength == headerSize {
				return d.completeFrame(d.pending, consumed)
			}
			continue
		}

		need := d.frameLength - len(d.pending)
		if need > len(p) {
			d.pending = append(d.pending, p...)
			consumed += len(p)
			p = nil
			return consumed, nil
		}

		frame := make([]byte, d.frameLength)
		copy(frame, d.pending)
		copy(frame[len(d.pending):], p[:need])
		consumed += need
		p = p[need:]
		n, err := d.completeFrame(frame, consumed)
		if err != nil {
			return n, err
		}
		return n, nil
	}
	return consumed, nil
}

func (d *Decoder) completeFrame(frame []byte, consumed int) (int, error) {
	d.pending = nil
	d.frameLength = 0

	message, err := decodeMessage(frame, d.header)
	d.header = Header{}
	if err != nil {
		d.pendingErr = err
		return consumed, err
	}
	d.pendingMessage = message
	return consumed, nil
}

// Next returns a decoded frame or retained protocol error, if one is ready.
func (d *Decoder) Next() (*Message, error) {
	if d.pendingErr != nil {
		err := d.pendingErr
		d.pendingErr = nil
		return nil, err
	}
	if d.pendingMessage != nil {
		message := d.pendingMessage
		d.pendingMessage = nil
		return message, nil
	}
	return nil, nil
}

func decodeMessage(raw []byte, header Header) (*Message, error) {
	if len(raw) != int(header.Length) {
		return nil, ErrConflictingLength
	}

	objects := make([]Object, 0, 4)
	offset := headerSize
	for offset < len(raw) {
		if len(raw)-offset < objectHeaderSize {
			return nil, ErrTruncatedObjectHeader
		}
		object := Object{
			CNum:   CNum(binary.BigEndian.Uint16(raw[offset : offset+2])),
			CType:  CType(raw[offset+2]),
			Length: raw[offset+3],
		}
		objectLength := int(object.Length)
		if objectLength < objectHeaderSize {
			return nil, ErrInvalidObjectLength
		}
		if objectLength%4 != 0 {
			return nil, ErrUnalignedObjectLength
		}
		if objectLength > len(raw)-offset {
			return nil, ErrObjectOverflow
		}
		object.Data = raw[offset+objectHeaderSize : offset+objectLength]
		objects = append(objects, object)
		offset += objectLength
	}
	if offset != len(raw) {
		return nil, ErrObjectOverflow
	}
	if err := validateSemantics(header.Opcode, objects); err != nil {
		return nil, err
	}
	return &Message{Header: header, Objects: objects, raw: raw}, nil
}

// AppendMessage appends an encoded frame to dst and returns the new slice.
func AppendMessage(dst []byte, message Message) ([]byte, error) {
	header := message.Header
	header.Version = Version1
	if err := validateEncodableHeader(header); err != nil {
		return dst, err
	}

	totalLength := headerSize
	encodedObjects := make([]Object, 0, len(message.Objects))
	for _, object := range message.Objects {
		if len(object.Data)%4 != 0 {
			return dst, ErrUnalignedObjectLength
		}
		objectLength := objectHeaderSize + len(object.Data)
		if objectLength > MaxObjectLength {
			return dst, ErrInvalidObjectLength
		}
		if object.Length != 0 && int(object.Length) != objectLength {
			return dst, ErrConflictingLength
		}
		object.Length = uint8(objectLength)
		if !validObjectType(object.CNum, object.CType) {
			return dst, ErrUnknownObjectType
		}
		if !validObjectSize(object) {
			return dst, ErrInvalidObjectSize
		}
		encodedObjects = append(encodedObjects, object)
		totalLength += objectLength
	}
	if err := validateSemantics(header.Opcode, encodedObjects); err != nil {
		return dst, err
	}
	if totalLength > MaxFrameSize {
		return dst, ErrFrameTooLarge
	}
	if header.Length != 0 && int(header.Length) != totalLength {
		return dst, ErrConflictingLength
	}
	header.Length = uint32(totalLength)

	needed := len(dst) + totalLength
	if cap(dst) < needed {
		grown := make([]byte, len(dst), needed)
		copy(grown, dst)
		dst = grown
	}
	out := dst[:len(dst)+totalLength]
	base := len(dst)
	out[base] = header.Version<<4 | header.Flags
	out[base+1] = byte(header.Opcode)
	binary.BigEndian.PutUint16(out[base+2:base+4], header.ClientType)
	binary.BigEndian.PutUint32(out[base+4:base+8], header.Length)

	offset := base + headerSize
	for _, object := range encodedObjects {
		binary.BigEndian.PutUint16(out[offset:offset+2], uint16(object.CNum))
		out[offset+2] = byte(object.CType)
		out[offset+3] = byte(objectHeaderSize + len(object.Data))
		offset += objectHeaderSize
		offset += copy(out[offset:], object.Data)
	}
	return out, nil
}

// Marshal returns an independently allocated encoded frame.
func Marshal(message Message) ([]byte, error) {
	return AppendMessage(nil, message)
}

func validateEncodableHeader(h Header) error {
	if h.Version != Version1 {
		return fmt.Errorf("%w: got %d", ErrUnsupportedVersion, h.Version)
	}
	if h.Flags&reservedFlagMask != 0 {
		return fmt.Errorf("%w: 0x%02x", ErrReservedFlag, h.Flags)
	}
	if !h.Opcode.Valid() {
		return fmt.Errorf("%w: %d", ErrUnknownOpcode, uint8(h.Opcode))
	}
	return nil
}
