// Package uwsgi provides incremental and one-shot codecs for the uWSGI
// binary protocol used on proxy and upstream byte streams.
package uwsgi

import (
	"encoding/binary"
	"errors"
	"fmt"
)

const (
	// HeaderSize is the fixed uWSGI binary frame header size.
	HeaderSize = 4
	// MaxDataSize is the largest payload expressible by the 16-bit data size.
	MaxDataSize = 1<<16 - 1
)

var (
	ErrEmptyPacket      = errors.New("uwsgi: empty packet")
	ErrShortPacket      = errors.New("uwsgi: short packet")
	ErrFrameTooLarge    = errors.New("uwsgi: frame data size exceeds uint16")
	ErrInvalidFrame     = errors.New("uwsgi: invalid frame fields")
	ErrVarTooLarge      = errors.New("uwsgi: dictionary key or value exceeds uint16")
	ErrDictSize         = errors.New("uwsgi: declared dictionary size exceeds data size")
	ErrInvalidDictSize  = errors.New("uwsgi: invalid dictionary size")
	ErrVarLenTruncated  = errors.New("uwsgi: variable length declaration crosses dictionary boundary")
	ErrVarDataTruncated = errors.New("uwsgi: variable data crosses dictionary boundary")
)

type Variable struct {
	// Key and Value reference storage owned by the decoded Frame.
	Key   []byte
	Value []byte
}

type Frame struct {
	// Modifier1 selects request encoding. Zero means a uWSGI dictionary plus body.
	Modifier1 byte
	// Modifier2 is preserved as an opaque modifier.
	Modifier2 byte
	// Data contains the complete frame payload.
	Data []byte
	// Body contains Data for non-zero Modifier1, or the bytes after the dictionary.
	Body []byte
	// Vars contains dictionary variables when Modifier1 is zero.
	Vars []Variable
}

type ParseError struct {
	// Offset is the frame-relative byte offset where the malformed construct begins.
	Offset int
	Err    error
}

func (e *ParseError) Error() string {
	return fmt.Sprintf("uwsgi: parse error at offset %d: %v", e.Offset, e.Err)
}

func (e *ParseError) Unwrap() error {
	return e.Err
}

type Decoder struct {
	pending []byte
	frame   *Frame
	phase   int
	offset  int
	err     error
	done    bool
}

// NewDecoder returns a decoder for one reusable byte stream.
func NewDecoder() *Decoder {
	return &Decoder{}
}

// Reset clears the current frame while retaining no input bytes.
func (d *Decoder) Reset() {
	d.pending = d.pending[:0]
	d.frame = nil
	d.phase = 0
	d.offset = 0
	d.err = nil
	d.done = false
}

// Feed consumes a prefix of input and returns a complete frame when available.
// The returned count tells the caller how many input bytes were consumed;
// bytes belonging to a later frame remain under caller control until Reset.
func (d *Decoder) Feed(input []byte) (int, *Frame, error) {
	consumed := 0
	if d.done {
		return 0, nil, d.err
	}
	for {
		switch d.phase {
		case 0:
			if len(input) == 0 {
				return consumed, nil, nil
			}
			need := HeaderSize - len(d.pending)
			count := min(need, len(input))
			d.pending = append(d.pending, input[:count]...)
			input = input[count:]
			consumed += count
			if len(d.pending) < HeaderSize {
				return consumed, nil, nil
			}
			dataSize := int(binary.LittleEndian.Uint16(d.pending[1:3]))
			d.frame = &Frame{
				Modifier1: d.pending[0],
				Modifier2: d.pending[3],
				Data:      make([]byte, dataSize),
			}
			d.pending = d.pending[:0]
			d.offset = 0
			d.phase = 1
		case 1:
			if len(input) == 0 {
				if d.offset < len(d.frame.Data) {
					return consumed, nil, nil
				}
				return d.parseFrameResult(consumed)
			}
			need := len(d.frame.Data) - d.offset
			count := min(need, len(input))
			copy(d.frame.Data[d.offset:d.offset+count], input[:count])
			input = input[count:]
			consumed += count
			d.offset += count
			if d.offset < len(d.frame.Data) {
				return consumed, nil, nil
			}
			return d.parseFrameResult(consumed)
		}
	}
}

func (d *Decoder) parseFrameResult(consumed int) (int, *Frame, error) {
	if err := d.parseFrame(); err != nil {
		d.err = err
		d.done = true
		return consumed, nil, err
	}
	d.phase = 1
	d.done = true
	return consumed, d.frame, nil
}

func (d *Decoder) parseFrame() error {
	frame := d.frame
	if frame.Modifier1 != 0 {
		frame.Body = frame.Data
		return nil
	}
	if len(frame.Data) == 0 {
		return nil
	}

	dictSize := int(binary.LittleEndian.Uint16(frame.Data[0:2]))
	if dictSize < 2 {
		return &ParseError{Offset: HeaderSize, Err: ErrInvalidDictSize}
	}
	if dictSize > len(frame.Data) {
		return &ParseError{Offset: HeaderSize, Err: ErrDictSize}
	}

	pos := 2
	vars := frame.Vars[:0]
	for pos < dictSize {
		if pos+2 > dictSize {
			return &ParseError{Offset: HeaderSize + pos, Err: ErrVarLenTruncated}
		}
		keyLen := int(binary.LittleEndian.Uint16(frame.Data[pos : pos+2]))
		keyLenOffset := pos
		pos += 2
		if pos+keyLen > dictSize {
			return &ParseError{Offset: HeaderSize + keyLenOffset, Err: ErrVarDataTruncated}
		}
		key := frame.Data[pos : pos+keyLen]
		pos += keyLen

		if pos+2 > dictSize {
			return &ParseError{Offset: HeaderSize + pos, Err: ErrVarLenTruncated}
		}
		valueLen := int(binary.LittleEndian.Uint16(frame.Data[pos : pos+2]))
		valueLenOffset := pos
		pos += 2
		if pos+valueLen > dictSize {
			return &ParseError{Offset: HeaderSize + valueLenOffset, Err: ErrVarDataTruncated}
		}
		value := frame.Data[pos : pos+valueLen]
		pos += valueLen

		vars = append(vars, Variable{Key: key, Value: value})
	}
	frame.Vars = vars
	frame.Body = frame.Data[dictSize:]
	return nil
}

// Decode parses one complete frame and rejects trailing or truncated bytes.
func Decode(packet []byte) (*Frame, error) {
	if len(packet) == 0 {
		return nil, ErrEmptyPacket
	}
	if len(packet) < HeaderSize {
		return nil, ErrShortPacket
	}
	dataSize := int(binary.LittleEndian.Uint16(packet[1:3]))
	if len(packet) != HeaderSize+dataSize {
		return nil, ErrShortPacket
	}
	decoder := NewDecoder()
	consumed, frame, err := decoder.Feed(packet)
	if err != nil {
		return nil, err
	}
	if frame == nil || consumed != len(packet) {
		return nil, ErrShortPacket
	}
	return frame, nil
}

// AppendFrame appends an encoded frame to dst.
func AppendFrame(dst []byte, frame Frame) ([]byte, error) {
	if frame.Modifier1 == 0 {
		if len(frame.Data) > 0 {
			return nil, ErrInvalidFrame
		}
		dictionary, err := marshalVariables(frame.Vars)
		if err != nil {
			return nil, err
		}
		totalSize := len(dictionary) + len(frame.Body)
		if totalSize > MaxDataSize {
			return nil, ErrFrameTooLarge
		}
		start := len(dst)
		dst = append(dst, 0, 0, 0, 0)
		dst = append(dst, dictionary...)
		dst = append(dst, frame.Body...)
		binary.LittleEndian.PutUint16(dst[start+1:start+3], uint16(totalSize))
		dst[start] = frame.Modifier1
		dst[start+3] = frame.Modifier2
		return dst, nil
	}

	if len(frame.Vars) > 0 || len(frame.Body) > 0 {
		return nil, ErrInvalidFrame
	}
	if len(frame.Data) > MaxDataSize {
		return nil, ErrFrameTooLarge
	}
	start := len(dst)
	dst = append(dst, 0, 0, 0, 0)
	dst = append(dst, frame.Data...)
	binary.LittleEndian.PutUint16(dst[start+1:start+3], uint16(len(frame.Data)))
	dst[start] = frame.Modifier1
	dst[start+3] = frame.Modifier2
	return dst, nil
}

// Marshal encodes one frame into a new byte slice.
func Marshal(frame Frame) ([]byte, error) {
	return AppendFrame(make([]byte, 0, HeaderSize), frame)
}

func marshalVariables(vars []Variable) ([]byte, error) {
	total := 2
	for _, variable := range vars {
		if len(variable.Key) > MaxDataSize || len(variable.Value) > MaxDataSize {
			return nil, ErrVarTooLarge
		}
		total += 4 + len(variable.Key) + len(variable.Value)
	}
	if total > MaxDataSize {
		return nil, ErrFrameTooLarge
	}

	dictionary := make([]byte, 0, total)
	dictionary = binary.LittleEndian.AppendUint16(dictionary, uint16(total))
	var length [2]byte
	for _, variable := range vars {
		binary.LittleEndian.PutUint16(length[:], uint16(len(variable.Key)))
		dictionary = append(dictionary, length[:]...)
		dictionary = append(dictionary, variable.Key...)
		binary.LittleEndian.PutUint16(length[:], uint16(len(variable.Value)))
		dictionary = append(dictionary, length[:]...)
		dictionary = append(dictionary, variable.Value...)
	}
	return dictionary, nil
}
