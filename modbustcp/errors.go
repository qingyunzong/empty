package modbustcp

import "errors"

var (
	ErrPDULength           = errors.New("modbus tcp: invalid PDU length")
	ErrUnknownFunctionCode = errors.New("modbus tcp: unsupported function code")
	ErrByteCount           = errors.New("modbus tcp: byte count does not match payload")
	ErrQuantity            = errors.New("modbus tcp: register or bit quantity out of range")
	ErrAddress             = errors.New("modbus tcp: address out of range")
	ErrValue               = errors.New("modbus tcp: invalid value")
	ErrDirection           = errors.New("modbus tcp: function code cannot be used in this direction")
	ErrFileRecord          = errors.New("modbus tcp: invalid file record")
	ErrExceptionCode       = errors.New("modbus tcp: invalid exception PDU")
)
