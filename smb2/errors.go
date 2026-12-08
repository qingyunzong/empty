package smb2

import "errors"

var (
	ErrTruncated            = errors.New("smb2: truncated frame or field")
	ErrMalformed            = errors.New("smb2: malformed frame")
	ErrUnalignedLink        = errors.New("smb2: NextCommand is not 8-byte aligned")
	ErrCircularLink         = errors.New("smb2: circular or backward NextCommand")
	ErrLengthOverflow       = errors.New("smb2: field length exceeds frame bounds")
	ErrOffsetOverflow       = errors.New("smb2: field offset overflows or points outside frame")
	ErrUnalignedContext     = errors.New("smb2: context is not 8-byte aligned")
	ErrInvalidCommand       = errors.New("smb2: invalid command")
	ErrInvalidDirection     = errors.New("smb2: invalid command direction")
	ErrInvalidCompression   = errors.New("smb2: invalid compression transform")
	ErrUnsupportedTransform = errors.New("smb2: unsupported transform")
)
