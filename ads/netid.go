package ads

import (
	"errors"
	"strconv"
	"strings"
)

// ErrNetID is returned when a string is not a valid six-component AMS Net ID.
var ErrNetID = errors.New("ads: invalid AMS Net ID")

// ParseNetID parses dotted notation such as "10.0.0.1.1.1" into a NetID.
func ParseNetID(s string) (NetID, error) {
	var id NetID
	parts := strings.Split(s, ".")
	if len(parts) != 6 {
		return id, ErrNetID
	}
	for i, p := range parts {
		v, err := strconv.ParseUint(p, 10, 8)
		if err != nil {
			return id, ErrNetID
		}
		id[i] = byte(v)
	}
	return id, nil
}

// MustParseNetID parses a Net ID or panics. Intended for constants and tests.
func MustParseNetID(s string) NetID {
	id, err := ParseNetID(s)
	if err != nil {
		panic(err)
	}
	return id
}
