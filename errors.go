package framecodec

import "errors"

var (
	ErrPacketTooLarge  = errors.New("framecodec: packet exceeds 8 MiB limit")
	ErrTruncated       = errors.New("framecodec: truncated packet")
	ErrAddressTooLong  = errors.New("framecodec: Q.922 address exceeds 4 octets without EA=1")
	ErrAddressTooShort = errors.New("framecodec: Q.922 address must be at least 2 octets")
	ErrBadPad          = errors.New("framecodec: Frame Relay pad octet is not zero")
	ErrBadSNAP         = errors.New("framecodec: truncated or malformed SNAP header")
	ErrAAL5Alignment   = errors.New("framecodec: AAL5 CPCS-PDU is not a positive multiple of 48 octets")
	ErrAAL5Length      = errors.New("framecodec: AAL5 trailer length exceeds physical body")
	ErrAAL5Padding     = errors.New("framecodec: AAL5 padding exceeds 47 octets")
	ErrAAL5CRC         = errors.New("framecodec: AAL5 CRC-32 mismatch")
	ErrInvalidDLCI     = errors.New("framecodec: DLCI exceeds 10 bits")
	ErrInvalidAddress  = errors.New("framecodec: Q.922 address length must be 2 to 4 octets")
	ErrAAL5TooLong     = errors.New("framecodec: AAL5 payload exceeds 16-bit Length field")
	ErrInvalidLimit    = errors.New("framecodec: stream limit must be between 1 and 8 MiB")
)
