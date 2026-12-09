// Package drda is the module-root import facade for the streaming DRDA
// verification implementation in ./drda. Connectors may import either
// prescreen.local/ps-fb9725c594 or prescreen.local/ps-fb9725c594/drda; both
// expose the same API and share one implementation.
package drda

import core "prescreen.local/ps-fb9725c594/drda"

const (
	HeaderSize               = core.HeaderSize
	Magic                    = core.Magic
	MinDSSLength             = core.MinDSSLength
	MinDDMObjectLength       = core.MinDDMObjectLength
	MaxDSSLength             = core.MaxDSSLength
	ExtendedLengthMarker     = core.ExtendedLengthMarker
	ExtendedLengthPrefixSize = core.ExtendedLengthPrefixSize
	ExtendedDDMHeaderSize    = core.ExtendedDDMHeaderSize
)

const (
	FlagReserved        = core.FlagReserved
	FlagChained         = core.FlagChained
	FlagContinue        = core.FlagContinue
	FlagSameCorrelation = core.FlagSameCorrelation
	FormatTypeMask      = core.FormatTypeMask
)

const (
	DSSUnknown               = core.DSSUnknown
	DSSRequest               = core.DSSRequest
	DSSReply                 = core.DSSReply
	DSSObject                = core.DSSObject
	DSSObjectNoReplyRequired = core.DSSObjectNoReplyRequired
)

const (
	CodeDSSLengthTooShort                = core.CodeDSSLengthTooShort
	CodeDSSLengthMismatch                = core.CodeDSSLengthMismatch
	CodeBadMagic                         = core.CodeBadMagic
	CodeUnsupportedFormat                = core.CodeUnsupportedFormat
	CodeContinuationNotFound             = core.CodeContinuationNotFound
	CodeChainingWithoutNextDSS           = core.CodeChainingWithoutNextDSS
	CodeObjectLengthLessThanFour         = core.CodeObjectLengthLessThanFour
	CodeObjectLengthMismatch             = core.CodeObjectLengthMismatch
	CodeObjectLengthGreaterMaximum       = core.CodeObjectLengthGreaterMaximum
	CodeObjectLengthLessThanMinimum      = core.CodeObjectLengthLessThanMinimum
	CodeObjectLengthNotAllowed           = core.CodeObjectLengthNotAllowed
	CodeWrongExtendedLength              = core.CodeWrongExtendedLength
	CodeInvalidCorrelator                = core.CodeInvalidCorrelator
	CodeReservedValueNotAllowed          = core.CodeReservedValueNotAllowed
	CodeDSSContinuationTooSmall          = core.CodeDSSContinuationTooSmall
	CodeChainSameCorrelationWithoutChain = core.CodeChainSameCorrelationWithoutChain
	CodeCorrelationMismatchAfterHint     = core.CodeCorrelationMismatchAfterHint
	CodeChainContinueWithoutChain        = core.CodeChainContinueWithoutChain
	CodeInvalidCodePoint                 = core.CodeInvalidCodePoint
)

var ErrTruncated = core.ErrTruncated

type (
	Code          = core.Code
	FormatFlag    = core.FormatFlag
	Flags         = core.Flags
	DSSType       = core.DSSType
	ProtocolError = core.ProtocolError
	Error         = core.Error
	Config        = core.Config
	Option        = core.Option
	Frame         = core.Frame
	Object        = core.Object
	ChainState    = core.ChainState
	ChainTracker  = core.ChainTracker
	Decoder       = core.Decoder
	Encoder       = core.Encoder
	StreamParser  = core.StreamParser
	Parser        = core.Parser
	Reader        = core.Reader
	Writer        = core.Writer
)

var (
	AsProtocolError = core.AsProtocolError

	DefaultConfig = core.DefaultConfig

	WithMaxFrameLength            = core.WithMaxFrameLength
	WithMaxObjectLength           = core.WithMaxObjectLength
	WithDDMValidation             = core.WithDDMValidation
	WithChainValidation           = core.WithChainValidation
	WithStrictFormat              = core.WithStrictFormat
	WithExtendedLength            = core.WithExtendedLength
	WithNonZeroRequestCorrelation = core.WithNonZeroRequestCorrelation

	ParseFrame      = core.ParseFrame
	ParseStream     = core.ParseStream
	VerifyBytes     = core.VerifyBytes
	WriteFrame      = core.WriteFrame
	EncodeFrames    = core.EncodeFrames
	IsProtocolError = core.IsProtocolError
	ParseDDMObjects = core.ParseDDMObjects
	ParseDDM        = core.ParseDDM
	BuildFormat     = core.BuildFormat
	NewFrame        = core.NewFrame
	EncodeFrame     = core.EncodeFrame
	NewChainTracker = core.NewChainTracker
	ValidateChain   = core.ValidateChain
	NewDecoder      = core.NewDecoder
	Decode          = core.Decode
	NewEncoder      = core.NewEncoder
	NewStreamParser = core.NewStreamParser
	NewParser       = core.NewParser
	NewReader       = core.NewReader
	NewWriter       = core.NewWriter
	ParseDSS        = core.ParseDSS
	DecodeDSS       = core.DecodeDSS
	EncodeDSS       = core.EncodeDSS
	VerifyDSS       = core.VerifyDSS
)
