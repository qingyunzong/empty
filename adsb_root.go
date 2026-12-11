// Package adsb provides a root-module convenience alias for the canonical
// implementation in prescreen.local/ps-6cb019c03b/adsb.
package adsb

import core "prescreen.local/ps-6cb019c03b/adsb"

const (
	ShortFrameBits       = core.ShortFrameBits
	LongFrameBits        = core.LongFrameBits
	ShortFrameBytes      = core.ShortFrameBytes
	LongFrameBytes       = core.LongFrameBytes
	MaxFrameBytes        = core.MaxFrameBytes
	CRCPolynomial        = core.CRCPolynomial
	CRCSize              = core.CRCSize
	CPRWidth             = core.CPRWidth
	CPRModulus           = core.CPRModulus
	CPRNZ                = core.CPRNZ
	DefaultCPRPairWindow = core.DefaultCPRPairWindow
)

var (
	ErrEmptyFrame          = core.ErrEmptyFrame
	ErrNilFrame            = core.ErrNilFrame
	ErrFrameLength         = core.ErrFrameLength
	ErrDFLengthMismatch    = core.ErrDFLengthMismatch
	ErrTruncated           = core.ErrTruncated
	ErrCRC                 = core.ErrCRC
	ErrInvalidDF           = core.ErrInvalidDF
	ErrInvalidBody         = core.ErrInvalidBody
	ErrInvalidCPR          = core.ErrInvalidCPR
	ErrCPRTimeWindow       = core.ErrCPRTimeWindow
	ErrNotAirbornePosition = core.ErrNotAirbornePosition
	ErrCPRParity           = core.ErrCPRParity
	ErrMessageType         = core.ErrMessageType
	ErrInvalidHex          = core.ErrInvalidHex
)

type (
	Error          = core.Error
	Frame          = core.Frame
	Result         = core.Result
	StreamDecoder  = core.StreamDecoder
	Decoder        = core.Decoder
	Position       = core.Position
	PositionReport = core.PositionReport
	CPRPair        = core.CPRPair
	CPRWindow      = core.CPRWindow
)

var (
	CRC24                 = core.CRC24
	VerifyCRC             = core.VerifyCRC
	FrameBytesForDF       = core.FrameBytesForDF
	FrameBitsForDF        = core.FrameBitsForDF
	Decode                = core.Decode
	DecodeFrame           = core.DecodeFrame
	DecodeHex             = core.DecodeHex
	DecodeStream          = core.DecodeStream
	DecodeBytes           = core.DecodeBytes
	Encode                = core.Encode
	EncodeFrame           = core.EncodeFrame
	EncodeFrameInto       = core.EncodeFrameInto
	EncodeHex             = core.EncodeHex
	MustEncodeFrame       = core.MustEncodeFrame
	NewStreamDecoder      = core.NewStreamDecoder
	NewDecoder            = core.NewDecoder
	DecodeCPRPair         = core.DecodeCPRPair
	PairPosition          = core.PairPosition
	ParseAirbornePosition = core.ParseAirbornePosition
	DecodeIdentification  = core.DecodeIdentification
	NewCPRWindow          = core.NewCPRWindow
)
