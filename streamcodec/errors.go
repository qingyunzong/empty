package streamcodec

import "errors"

var (
	// ErrNeedMoreData is returned by Decoder.Next when the buffered bytes
	// do not yet contain a complete frame.
	ErrNeedMoreData = errors.New("streamcodec: need more data")

	// ErrFrameTooLarge is returned when a frame header declares a payload
	// larger than the configured maximum.
	ErrFrameTooLarge = errors.New("streamcodec: frame payload exceeds maximum")

	// ErrUnknownKind is returned for a frame whose kind byte is not recognized.
	ErrUnknownKind = errors.New("streamcodec: unknown frame kind")

	// ErrTruncated is returned when a section or frame declares more bytes
	// than remain available.
	ErrTruncated = errors.New("streamcodec: declared length exceeds available bytes")

	// ErrChecksum is returned when a DisplayID section checksum does not
	// validate (sum of all section bytes mod 256 must be zero).
	ErrChecksum = errors.New("streamcodec: section checksum mismatch")

	// ErrPayloadOverrun is returned when a data block declares a payload
	// length that extends past the end of its enclosing section payload.
	ErrPayloadOverrun = errors.New("streamcodec: data block payload overruns section")

	// ErrReservedBits is returned when reserved bits of a data block
	// revision/flags byte are set.
	ErrReservedBits = errors.New("streamcodec: reserved revision bits set")

	// ErrBadVersion is returned when a DisplayID base section does not carry
	// the expected 2.0 version tag.
	ErrBadVersion = errors.New("streamcodec: unexpected DisplayID version tag")

	// ErrBadExtension is returned when an extension section carries an
	// unexpected tag.
	ErrBadExtension = errors.New("streamcodec: unexpected extension tag")

	// ErrBadPadding is returned when non-zero bytes follow a padding marker.
	ErrBadPadding = errors.New("streamcodec: non-zero byte in section padding")

	// ErrBadLength is returned when an SPD frame does not have the exact
	// JEDEC DDR5 SPD size.
	ErrBadLength = errors.New("streamcodec: invalid SPD frame length")

	// ErrUnsupportedDRAM is returned when the SPD DRAM device type byte is
	// not DDR5 SDRAM.
	ErrUnsupportedDRAM = errors.New("streamcodec: unsupported DRAM device type")

	// ErrCRC is returned when an SPD CRC-16 check fails.
	ErrCRC = errors.New("streamcodec: SPD CRC-16 mismatch")
)
