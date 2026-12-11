package adsb

import (
	"encoding/hex"
	"errors"
)

// ErrInvalidHex is returned when a hexadecimal frame argument cannot decode.
var ErrInvalidHex = errors.New("adsb: invalid hexadecimal frame")

// Decode is a concise alias for DecodeFrame.
func Decode(data []byte) (*Frame, error) {
	return DecodeFrame(data)
}

// Encode is a concise alias for EncodeFrame.
func Encode(df uint8, body []byte) ([]byte, error) {
	return EncodeFrame(df, body)
}

// DecodeHex decodes a complete 14- or 28-character hexadecimal Mode-S frame.
func DecodeHex(text string) (*Frame, error) {
	data, err := hex.DecodeString(text)
	if err != nil {
		return nil, &Error{Kind: ErrInvalidHex, Offset: -1}
	}
	return DecodeFrame(data)
}

// EncodeHex encodes a body supplied as hexadecimal bytes before CRC append.
func EncodeHex(df uint8, bodyHex string) ([]byte, error) {
	body, err := hex.DecodeString(bodyHex)
	if err != nil {
		return nil, &Error{Kind: ErrInvalidHex, DF: df, Offset: -1}
	}
	return EncodeFrame(df, body)
}
