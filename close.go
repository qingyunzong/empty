package wsframe

import (
	"fmt"
	"unicode/utf8"
)

func validCloseCode(code uint16) bool {
	switch {
	case code >= 1000 && code <= 1003:
		return true
	case code >= 1007 && code <= 1011:
		return true
	case code >= 3000 && code <= 4999:
		return true
	default:
		return false
	}
}

func validateClosePayload(payload []byte) error {
	if len(payload) == 0 {
		return nil
	}
	if len(payload) == 1 {
		return fmt.Errorf("%w: close payload requires a two-byte status code", ErrInvalidCloseFrame)
	}
	code := uint16(payload[0])<<8 | uint16(payload[1])
	if !validCloseCode(code) {
		return fmt.Errorf("%w: status code %d is not allowed on the wire", ErrInvalidCloseFrame, code)
	}
	if !utf8.Valid(payload[2:]) {
		return fmt.Errorf("%w: close reason is not valid UTF-8", ErrInvalidCloseFrame)
	}
	return nil
}
