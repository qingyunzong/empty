// Package nsq is a thin import alias for the streaming NSQ V2 codec in
// package nsqcodec. It re-exports the full public API so a Go proxy can
// import either path:
//
//	import nsq "prescreen.local/ps-0d9bed342c/nsq"
//
// The implementation lives in prescreen.local/ps-0d9bed342c/nsqcodec.
package nsq

import (
	"io"

	"prescreen.local/ps-0d9bed342c/nsqcodec"
)

// Types.
type (
	Config        = nsqcodec.Config
	Mode          = nsqcodec.Mode
	Kind          = nsqcodec.Kind
	FrameType     = nsqcodec.FrameType
	MessageID     = nsqcodec.MessageID
	Record        = nsqcodec.Record
	MPUB          = nsqcodec.MPUB
	Stream        = nsqcodec.Stream
	Decoder       = nsqcodec.Decoder
	ProtocolError = nsqcodec.ProtocolError
)

// Constants.
const (
	Magic                = nsqcodec.Magic
	MagicSize            = nsqcodec.MagicSize
	MsgIDSize            = nsqcodec.MsgIDSize
	DefaultMaxFrameSize  = nsqcodec.DefaultMaxFrameSize
	DefaultReadChunkSize = nsqcodec.DefaultReadChunkSize
	MaxCommandLine       = nsqcodec.MaxCommandLine

	CmdIdentify = nsqcodec.CmdIdentify
	CmdPUB      = nsqcodec.CmdPUB
	CmdMPUB     = nsqcodec.CmdMPUB
	CmdRDY      = nsqcodec.CmdRDY
	CmdFIN      = nsqcodec.CmdFIN
	CmdREQ      = nsqcodec.CmdREQ
	CmdTOUCH    = nsqcodec.CmdTOUCH
	CmdSUB      = nsqcodec.CmdSUB
	CmdNOP      = nsqcodec.CmdNOP
	CmdCLS      = nsqcodec.CmdCLS

	FrameResponse = nsqcodec.FrameResponse
	FrameError    = nsqcodec.FrameError
	FrameMessage  = nsqcodec.FrameMessage

	ModeClient = nsqcodec.ModeClient
	ModeServer = nsqcodec.ModeServer

	KindMagic   = nsqcodec.KindMagic
	KindCommand = nsqcodec.KindCommand
	KindFrame   = nsqcodec.KindFrame
)

// Sentinel errors.
var (
	ErrBadMagic         = nsqcodec.ErrBadMagic
	ErrFrameTooLarge    = nsqcodec.ErrFrameTooLarge
	ErrFrameLength      = nsqcodec.ErrFrameLength
	ErrLineTooLong      = nsqcodec.ErrLineTooLong
	ErrEmptyLine        = nsqcodec.ErrEmptyLine
	ErrMPUBBounds       = nsqcodec.ErrMPUBBounds
	ErrMPUBCount        = nsqcodec.ErrMPUBCount
	ErrMessageLayout    = nsqcodec.ErrMessageLayout
	ErrBadMessageID     = nsqcodec.ErrBadMessageID
	ErrUnknownFrameType = nsqcodec.ErrUnknownFrameType
	ErrNeedMore         = nsqcodec.ErrNeedMore
)

// Constructors and helpers.
func NewDecoder(r io.Reader, cfg Config) *Decoder { return nsqcodec.NewDecoder(r, cfg) }
func NewCommandDecoder(r io.Reader) *Decoder      { return nsqcodec.NewCommandDecoder(r) }
func NewFrameDecoder(r io.Reader) *Decoder        { return nsqcodec.NewFrameDecoder(r) }
func NewStream(cfg Config) *Stream                { return nsqcodec.NewStream(cfg) }

func DecodeAll(data []byte, cfg Config) ([]*Record, error) {
	return nsqcodec.DecodeAll(data, cfg)
}

func IsFatalError(err error) bool { return nsqcodec.IsFatalError(err) }

func ParseMessageID(token string) (MessageID, error) { return nsqcodec.ParseMessageID(token) }
func ValidateMPUB(body []byte) (uint32, []byte, error) {
	return nsqcodec.ValidateMPUB(body)
}
func ParseMPUB(body []byte) (uint32, [][]byte, error) { return nsqcodec.ParseMPUB(body) }

func AppendMagic(dst []byte) []byte                  { return nsqcodec.AppendMagic(dst) }
func WriteMagic(w io.Writer) error                   { return nsqcodec.WriteMagic(w) }
func AppendLine(dst []byte, tokens ...string) []byte { return nsqcodec.AppendLine(dst, tokens...) }
func AppendLengthPrefix(dst []byte, length int) []byte {
	return nsqcodec.AppendLengthPrefix(dst, length)
}
func AppendLengthBody(dst, body []byte) []byte { return nsqcodec.AppendLengthBody(dst, body) }
func EncodeCommand(tokens ...string) []byte    { return nsqcodec.EncodeCommand(tokens...) }
func EncodeBodyCommand(name string, args []string, body []byte) []byte {
	return nsqcodec.EncodeBodyCommand(name, args, body)
}
func EncodeIdentify(jsonBody []byte) []byte           { return nsqcodec.EncodeIdentify(jsonBody) }
func EncodePUB(topic string, body []byte) []byte      { return nsqcodec.EncodePUB(topic, body) }
func EncodeRDY(count int64) []byte                    { return nsqcodec.EncodeRDY(count) }
func EncodeFIN(id MessageID) []byte                   { return nsqcodec.EncodeFIN(id) }
func EncodeFINToken(token string) []byte              { return nsqcodec.EncodeFINToken(token) }
func EncodeREQ(id MessageID, timeoutMS int64) []byte  { return nsqcodec.EncodeREQ(id, timeoutMS) }
func BuildMPUBBody(messages [][]byte) ([]byte, error) { return nsqcodec.BuildMPUBBody(messages) }
func EncodeMPUB(topic string, messages [][]byte) ([]byte, error) {
	return nsqcodec.EncodeMPUB(topic, messages)
}
func AppendFrame(dst []byte, frameType FrameType, data []byte) []byte {
	return nsqcodec.AppendFrame(dst, frameType, data)
}
func EncodeFrame(frameType FrameType, data []byte) []byte {
	return nsqcodec.EncodeFrame(frameType, data)
}
func EncodeResponse(text string) []byte { return nsqcodec.EncodeResponse(text) }
func EncodeError(text string) []byte    { return nsqcodec.EncodeError(text) }
func EncodeMessageFrame(ts int64, attempts uint16, id MessageID, body []byte) []byte {
	return nsqcodec.EncodeMessageFrame(ts, attempts, id, body)
}
func WriteFrame(w io.Writer, frameType FrameType, data []byte) error {
	return nsqcodec.WriteFrame(w, frameType, data)
}
