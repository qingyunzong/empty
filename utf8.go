package wsframe

type utf8Validator struct {
	pending    [4]byte
	pendingLen int
	expected   int
}

func (v *utf8Validator) reset() {
	v.pending = [4]byte{}
	v.pendingLen = 0
	v.expected = 0
}

func (v *utf8Validator) write(p []byte) error {
	for _, b := range p {
		if v.pendingLen > 0 {
			minCont, maxCont := continuationBounds(v.pending[0], v.pendingLen)
			if b < minCont || b > maxCont {
				return ErrUTF8
			}
			v.pending[v.pendingLen] = b
			v.pendingLen++
			if v.pendingLen != v.expected {
				continue
			}
			r := decodeRune(v.pending[:v.expected])
			if r < 0 || r > 0x10FFFF || (r >= 0xD800 && r <= 0xDFFF) {
				return ErrUTF8
			}
			v.pendingLen = 0
			v.expected = 0
			continue
		}

		if b < 0x80 {
			continue
		}
		if b < 0xC2 || b > 0xF4 {
			return ErrUTF8
		}
		switch {
		case b <= 0xDF:
			v.expected = 2
		case b <= 0xEF:
			v.expected = 3
		case b <= 0xF4:
			v.expected = 4
		}
		v.pending[0] = b
		v.pendingLen = 1
	}
	return nil
}

func continuationBounds(first byte, position int) (byte, byte) {
	if position == 1 {
		switch first {
		case 0xE0:
			return 0xA0, 0xBF
		case 0xED:
			return 0x80, 0x9F
		case 0xF0:
			return 0x90, 0xBF
		case 0xF4:
			return 0x80, 0x8F
		}
	}
	return 0x80, 0xBF
}

func decodeRune(p []byte) rune {
	r := rune(p[0] & (0x7F >> uint(len(p))))
	for _, b := range p[1:] {
		r = r<<6 | rune(b&0x3F)
	}
	return r
}

func (v *utf8Validator) end() error {
	if v.pendingLen != 0 {
		return ErrUTF8
	}
	return nil
}

func validUTF8(p []byte) bool {
	var validator utf8Validator
	if err := validator.write(p); err != nil {
		return false
	}
	return validator.end() == nil
}
