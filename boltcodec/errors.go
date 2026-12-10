package boltcodec

import "errors"

var (
	ErrInvalidProtocol      = errors.New("boltcodec: invalid SOFABolt protocol code or version")
	ErrInvalidFrameType     = errors.New("boltcodec: invalid frame type")
	ErrInvalidCommandCode   = errors.New("boltcodec: command code does not fit protocol version")
	ErrInvalidLength        = errors.New("boltcodec: invalid variable segment length")
	ErrFrameTooLarge        = errors.New("boltcodec: frame exceeds configured maximum size")
	ErrChecksum             = errors.New("boltcodec: CRC32 checksum mismatch")
	ErrCRCNotSupported      = errors.New("boltcodec: protocol v1 does not support CRC32")
	ErrDecoderClosed        = errors.New("boltcodec: decoder is closed")
	ErrInvalidConfiguration = errors.New("boltcodec: invalid configuration")
	ErrInvalidFrame         = errors.New("boltcodec: invalid frame")
)

var errIncomplete = errors.New("incomplete frame")
