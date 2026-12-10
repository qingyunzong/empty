package wsframe

import "errors"

var (
	ErrProtocol          = errors.New("wsframe: websocket protocol violation")
	ErrUTF8              = errors.New("wsframe: invalid UTF-8")
	ErrFrameTooLarge     = errors.New("wsframe: frame payload exceeds limit")
	ErrMessageTooLarge   = errors.New("wsframe: message payload exceeds limit")
	ErrMaskRequired      = errors.New("wsframe: client frame must be masked")
	ErrUnexpectedMask    = errors.New("wsframe: server frame must not be masked")
	ErrInvalidOpcode     = errors.New("wsframe: reserved or unsupported opcode")
	ErrInvalidCloseFrame = errors.New("wsframe: invalid close frame")
)

var errIncompleteFrame = errors.New("wsframe: incomplete frame")
var errNegativeCount = errors.New("wsframe: negative Read/Write count")
