package prefixrt

import "errors"

var errBadIP = errors.New("prefixrt: invalid IP address")

// parseAddr parses an IPv4 dotted-quad or IPv6 text without allocating on the
// hot lookup path. It returns the normalized Addr and family. IPv4 bytes land
// in the low four bytes of Addr to match the trie layout. The boolean reports
// validity.
func parseAddr(s string) (Addr, Family, bool) {
	var a Addr
	if isV4Text(s) {
		octets, err := parseV4(s)
		if err != nil {
			return a, 0, false
		}
		copy(a[:4], octets[:])
		return a, V4, true
	}
	raw, err := parseV6(s)
	if err != nil {
		return a, 0, false
	}
	copy(a[:], raw[:])
	return a, V6, true
}

func isV4Text(s string) bool {
	for i := 0; i < len(s); i++ {
		if s[i] == ':' {
			return false
		}
		if s[i] == '.' {
			return true
		}
	}
	return false
}

func containsDot(s string) bool {
	for i := 0; i < len(s); i++ {
		if s[i] == '.' {
			return true
		}
	}
	return false
}

func parseV4(s string) ([4]byte, error) {
	var out [4]byte
	idx := 0
	val := 0
	haveDigit := false
	for i := 0; i <= len(s); i++ {
		if i == len(s) || s[i] == '.' {
			if !haveDigit || val > 255 || idx > 3 {
				return out, errBadIP
			}
			out[idx] = byte(val)
			idx++
			val = 0
			haveDigit = false
			if i == len(s) {
				break
			}
			continue
		}
		c := s[i]
		if c < '0' || c > '9' {
			return out, errBadIP
		}
		val = val*10 + int(c-'0')
		haveDigit = true
		if val > 255 {
			return out, errBadIP
		}
	}
	if idx != 4 {
		return out, errBadIP
	}
	return out, nil
}

// parseV6 handles the common IPv6 forms, including "::" compression and an
// embedded trailing IPv4 literal.
func parseV6(s string) ([16]byte, error) {
	var out [16]byte
	// Split around "::" at most once.
	doubleColon := -1
	for i := 0; i+1 < len(s); i++ {
		if s[i] == ':' && s[i+1] == ':' {
			if doubleColon >= 0 {
				return out, errBadIP
			}
			doubleColon = i
		}
	}

	var head, tail string
	if doubleColon >= 0 {
		head = s[:doubleColon]
		tail = s[doubleColon+2:]
	} else {
		head = s
	}

	headGroups, err := parseV6Groups(head)
	if err != nil {
		return out, err
	}
	tailGroups, err := parseV6Groups(tail)
	if err != nil {
		return out, err
	}

	var groups [8]uint16
	headCount, tailCount := 0, 0
	if len(head) > 0 {
		headCount = placeGroups(&groups, headGroups, 0)
	}
	if len(tail) > 0 {
		// Groups after "::" are right-aligned to the end of the address.
		tailCount = placeGroups(&groups, tailGroups, 8-len(tailGroups))
	}
	if doubleColon < 0 && headCount != 8 {
		return out, errBadIP
	}
	if doubleColon >= 0 && headCount+tailCount > 8 {
		return out, errBadIP
	}
	for i := 0; i < 8; i++ {
		out[i*2] = byte(groups[i] >> 8)
		out[i*2+1] = byte(groups[i])
	}
	return out, nil
}

func placeGroups(dst *[8]uint16, groups []uint16, start int) int {
	for i, g := range groups {
		if start+i < 8 {
			dst[start+i] = g
		}
	}
	return len(groups)
}

func parseV6Groups(seg string) ([]uint16, error) {
	if seg == "" {
		return nil, nil
	}
	// An embedded IPv4 literal (the segment contains a dot) occupies the
	// final 32 bits, i.e. the last two 16-bit groups.
	if containsDot(seg) {
		lastColon := -1
		for i := len(seg) - 1; i >= 0; i-- {
			if seg[i] == ':' {
				lastColon = i
				break
			}
		}
		var hexPart string
		v4Part := seg
		if lastColon >= 0 {
			hexPart = seg[:lastColon]
			v4Part = seg[lastColon+1:]
		}
		var groups []uint16
		if hexPart != "" {
			g, err := parseV6Groups(hexPart)
			if err != nil {
				return nil, err
			}
			groups = g
		}
		octets, err := parseV4(v4Part)
		if err != nil {
			return nil, err
		}
		groups = append(groups,
			uint16(octets[0])<<8|uint16(octets[1]),
			uint16(octets[2])<<8|uint16(octets[3]))
		return groups, nil
	}

	var groups []uint16
	start := 0
	for i := 0; i <= len(seg); i++ {
		if i != len(seg) && seg[i] != ':' {
			continue
		}
		token := seg[start:i]
		if len(token) == 0 || len(token) > 4 {
			return nil, errBadIP
		}
		var v uint16
		for k := 0; k < len(token); k++ {
			c := token[k]
			var d byte
			switch {
			case c >= '0' && c <= '9':
				d = c - '0'
			case c >= 'a' && c <= 'f':
				d = c - 'a' + 10
			case c >= 'A' && c <= 'F':
				d = c - 'A' + 10
			default:
				return nil, errBadIP
			}
			v = v<<4 | uint16(d)
		}
		groups = append(groups, v)
		if len(groups) > 8 {
			return nil, errBadIP
		}
		start = i + 1
		if i == len(seg) {
			break
		}
	}
	return groups, nil
}
