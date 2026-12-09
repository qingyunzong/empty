package spicestream

import (
	"bufio"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"sync"
)

type Config struct {
	Format      Format
	Channel     ChannelType
	Direction   Direction
	MaxBodySize uint32
	BufferSize  int
	Validator   MessageValidator
}

type Option func(*Config)

func WithFormat(format Format) Option {
	return func(c *Config) {
		c.Format = format
	}
}

func WithChannel(channel ChannelType, direction Direction) Option {
	return func(c *Config) {
		c.Channel = channel
		c.Direction = direction
	}
}

func WithDirection(direction Direction) Option {
	return func(c *Config) {
		c.Direction = direction
	}
}

func WithMaxBodySize(size uint32) Option {
	return func(c *Config) {
		if size != 0 && size <= HardMaxBodySize {
			c.MaxBodySize = size
		}
	}
}

func WithMessageValidator(validator MessageValidator) Option {
	return func(c *Config) {
		if validator != nil {
			c.Validator = validator
		}
	}
}

func WithBufferSize(size int) Option {
	return func(c *Config) {
		if size >= minReadBufferSize {
			c.BufferSize = size
		}
	}
}

type Reader struct {
	reader *bufio.Reader
	config Config
	mu     sync.Mutex
}

func NewReader(reader io.Reader, options ...Option) *Reader {
	config := Config{
		Format:      FormatFull,
		Direction:   DirectionBoth,
		MaxBodySize: DefaultMaxBodySize,
		BufferSize:  defaultReadBufferSize,
		Validator:   DefaultMessageValidator,
	}
	for _, option := range options {
		option(&config)
	}
	if config.Format != FormatFull && config.Format != FormatMini {
		config.Format = FormatFull
	}
	if config.MaxBodySize == 0 || config.MaxBodySize > HardMaxBodySize {
		config.MaxBodySize = DefaultMaxBodySize
	}
	if config.BufferSize < minReadBufferSize {
		config.BufferSize = defaultReadBufferSize
	}
	if config.Validator == nil {
		config.Validator = PermissiveValidator{}
	}

	return &Reader{
		reader: bufio.NewReaderSize(reader, config.BufferSize),
		config: config,
	}
}

func NewFullReader(reader io.Reader, options ...Option) *Reader {
	return NewReader(reader, append([]Option{WithFormat(FormatFull)}, options...)...)
}

func NewMiniReader(reader io.Reader, options ...Option) *Reader {
	return NewReader(reader, append([]Option{WithFormat(FormatMini)}, options...)...)
}

func DecodeFrame(reader io.Reader, format Format, options ...Option) (*Frame, error) {
	return NewReader(reader, append([]Option{WithFormat(format)}, options...)...).ReadFrame()
}

func (r *Reader) Config() Config {
	r.mu.Lock()
	defer r.mu.Unlock()
	return r.config
}

func (r *Reader) ReadFrame() (*Frame, error) {
	r.mu.Lock()
	defer r.mu.Unlock()
	return r.readFrameLocked()
}

func (r *Reader) readFrameLocked() (*Frame, error) {
	header, err := r.readHeaderLocked()
	if err != nil {
		return nil, err
	}

	if uint64(header.Size) > uint64(r.config.MaxBodySize) {
		return nil, frameBoundsError("read frame body size", uint64(header.Size),
			uint64(header.Size), uint64(r.config.MaxBodySize), ErrFrameTooLarge)
	}

	if header.Format == FormatFull && header.SubListOffset != 0 {
		if uint64(header.SubListOffset)+SubListCountSize > uint64(header.Size) {
			return nil, frameBoundsError("read SpiceSubMessageList location",
				uint64(header.SubListOffset), uint64(header.Size), 0, ErrSubList)
		}
	}

	body := make([]byte, header.Size)
	if _, err := io.ReadFull(r.reader, body); err != nil {
		return nil, fmt.Errorf("%w: type=%d declared_size=%d: %v",
			ErrShortBody, header.Type, header.Size, err)
	}

	frame := &Frame{Header: header, Body: body}
	if err := r.config.Validator.ValidateMessage(r.config.Channel, r.config.Direction, header.Type); err != nil {
		return nil, err
	}

	if header.Format == FormatFull && header.SubListOffset != 0 {
		subList, err := DecodeSubList(body, header.SubListOffset)
		if err != nil {
			return nil, err
		}
		for index := range subList.Offsets {
			subMessage, err := subList.Message(body, index)
			if err != nil {
				return nil, err
			}
			if err := r.config.Validator.ValidateMessage(r.config.Channel, r.config.Direction, subMessage.Type); err != nil {
				return nil, err
			}
		}
		frame.SubList = subList
	}

	return frame, nil
}

func (r *Reader) readHeaderLocked() (Header, error) {
	var raw [FullHeaderSize]byte
	headerLength := r.config.Format.HeaderSize()
	n, err := io.ReadFull(r.reader, raw[:headerLength])
	if err != nil {
		if errors.Is(err, io.EOF) && n == 0 {
			return Header{}, io.EOF
		}
		return Header{}, fmt.Errorf("%w: format=%s bytes_read=%d: %v",
			ErrShortHeader, r.config.Format, n, err)
	}

	header := Header{Format: r.config.Format}
	switch r.config.Format {
	case FormatFull:
		header.Serial = binary.LittleEndian.Uint64(raw[0:8])
		header.Type = binary.LittleEndian.Uint16(raw[8:10])
		header.Size = binary.LittleEndian.Uint32(raw[10:14])
		header.SubListOffset = binary.LittleEndian.Uint32(raw[14:18])
	case FormatMini:
		header.Type = binary.LittleEndian.Uint16(raw[0:2])
		header.Size = binary.LittleEndian.Uint32(raw[2:6])
	default:
		return Header{}, fmt.Errorf("%w: %d", ErrUnsupportedFormat, r.config.Format)
	}
	return header, nil
}
