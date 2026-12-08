package mqtt5

// validateMQTTString implements the MQTT 5.0 string rules (MQTT-1.5.3):
// the byte sequence must be well-formed UTF-8 (Unicode 12, no overlong
// encodings, no code points above U+10FFFF), must not contain U+0000 and
// must not contain UTF-16 surrogate code points (U+D800..U+DFFF).
//
// It is allocation-free and reports a precise Code so the caller can
// distinguish a malformed encoding from an embedded NUL or surrogate.
func validateMQTTString(s []byte) error {
	for i := 0; i < len(s); {
		b0 := s[i]
		switch {
		case b0 < 0x80:
			if b0 == 0 {
				return ErrNullInString
			}
			i++
		case b0 < 0xC2:
			// 0x80..0xBF stray continuation; 0xC0/0xC1 overlong 2-byte.
			return ErrBadUTF8
		case b0 < 0xE0:
			if i+1 >= len(s) || s[i+1]&0xC0 != 0x80 {
				return ErrBadUTF8
			}
			i += 2
		case b0 < 0xF0:
			if i+2 >= len(s) || s[i+1]&0xC0 != 0x80 || s[i+2]&0xC0 != 0x80 {
				return ErrBadUTF8
			}
			if b0 == 0xE0 && s[i+1] < 0xA0 {
				return ErrBadUTF8 // overlong encoding
			}
			if b0 == 0xED && s[i+1] >= 0xA0 {
				return ErrSurrogateInString // U+D800..U+DFFF
			}
			i += 3
		case b0 < 0xF5:
			if i+3 >= len(s) || s[i+1]&0xC0 != 0x80 ||
				s[i+2]&0xC0 != 0x80 || s[i+3]&0xC0 != 0x80 {
				return ErrBadUTF8
			}
			if b0 == 0xF0 && s[i+1] < 0x90 {
				return ErrBadUTF8 // overlong encoding
			}
			if b0 == 0xF4 && s[i+1] >= 0x90 {
				return ErrBadUTF8 // > U+10FFFF
			}
			i += 4
		default:
			// 0xF5..0xFF cannot start a legal UTF-8 sequence.
			return ErrBadUTF8
		}
	}
	return nil
}
