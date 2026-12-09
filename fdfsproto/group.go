package fdfsproto

import (
	"bytes"
	"errors"
	"fmt"
)

// GroupNameLen is the fixed width of the FastDFS group name field.
const GroupNameLen = 16

var (
	ErrGroupNameEmpty   = errors.New("fdfsproto: empty group name")
	ErrGroupNameTooLong = errors.New("fdfsproto: group name exceeds 16 bytes")
	ErrGroupNameChar    = errors.New("fdfsproto: illegal character in group name")
	ErrGroupNamePadding = errors.New("fdfsproto: group name not NUL-padded to 16 bytes")
	ErrGroupFieldSize   = errors.New("fdfsproto: group name field is not exactly 16 bytes")
)

// validGroupNameChar reports whether c may appear in a group name:
// letters, digits, '_', '-' and '.'. Everything else, including NUL and
// the MetaData separators, is rejected.
func validGroupNameChar(c byte) bool {
	switch {
	case c >= 'a' && c <= 'z', c >= 'A' && c <= 'Z', c >= '0' && c <= '9':
		return true
	case c == '_' || c == '-' || c == '.':
		return true
	}
	return false
}

// validateGroupName enforces non-empty, <= GroupNameLen, legal charset.
func validateGroupName(name string) error {
	if len(name) == 0 {
		return ErrGroupNameEmpty
	}
	if len(name) > GroupNameLen {
		return fmt.Errorf("%w: %d bytes", ErrGroupNameTooLong, len(name))
	}
	for i := 0; i < len(name); i++ {
		if !validGroupNameChar(name[i]) {
			return fmt.Errorf("%w: 0x%02x at offset %d", ErrGroupNameChar, name[i], i)
		}
	}
	return nil
}

// AppendGroupName validates name and appends its fixed 16-byte wire form:
// the name bytes followed by NUL padding. Names exactly 16 bytes long carry
// no terminator, matching the FastDFS layout.
func AppendGroupName(dst []byte, name string) ([]byte, error) {
	if err := validateGroupName(name); err != nil {
		return nil, err
	}
	var field [GroupNameLen]byte
	copy(field[:], name)
	return append(dst, field[:]...), nil
}

// ParseGroupName strictly decodes a fixed 16-byte group name field.
//
// The field must be exactly GroupNameLen bytes. The name runs up to the
// first NUL (or fills the whole field); every byte after that terminator
// must be NUL. Non-zero garbage in the padding region, an empty name, or
// illegal characters are all rejected, so a peer cannot smuggle a second
// interpretation of the field past the gateway.
func ParseGroupName(field []byte) (string, error) {
	if len(field) != GroupNameLen {
		return "", fmt.Errorf("%w: got %d", ErrGroupFieldSize, len(field))
	}
	name := field
	if i := bytes.IndexByte(field, 0); i >= 0 {
		name = field[:i]
		for _, c := range field[i+1:] {
			if c != 0 {
				return "", fmt.Errorf("%w: non-zero byte 0x%02x after terminator", ErrGroupNamePadding, c)
			}
		}
	}
	s := string(name)
	if err := validateGroupName(s); err != nil {
		return "", err
	}
	return s, nil
}
