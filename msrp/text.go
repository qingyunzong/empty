package msrp

func equalFold(left, right string) bool {
	if len(left) != len(right) {
		return false
	}
	for index := range left {
		a := left[index]
		b := right[index]
		if isASCIIUpper(a) {
			a += 'a' - 'A'
		}
		if isASCIIUpper(b) {
			b += 'a' - 'A'
		}
		if a != b {
			return false
		}
	}
	return true
}

func upperASCII(value string) string {
	buffer := []byte(value)
	for index, char := range buffer {
		if isASCIILower(char) {
			buffer[index] = char - 'a' + 'A'
		}
	}
	return string(buffer)
}

func isASCIIAlpha(char byte) bool {
	return isASCIIUpper(char) || isASCIILower(char)
}

func isASCIIUpper(char byte) bool {
	return char >= 'A' && char <= 'Z'
}

func isASCIILower(char byte) bool {
	return char >= 'a' && char <= 'z'
}

func isASCIIDigit(char byte) bool {
	return char >= '0' && char <= '9'
}

func validToken(value string) bool {
	if value == "" {
		return false
	}
	for index := 0; index < len(value); index++ {
		char := value[index]
		if isASCIIDigit(char) || isASCIIAlpha(char) {
			continue
		}
		switch char {
		case '!', '#', '$', '%', '&', '\'', '*', '+', '-', '.', '^', '_', '`', '|', '~':
		default:
			return false
		}
	}
	return true
}

func validTextString(value string) bool {
	for index := 0; index < len(value); index++ {
		char := value[index]
		if char != '\t' && (char < 32 || char > 126) {
			return false
		}
	}
	return true
}

func validTransactionID(value string) bool {
	if value == "" || len(value) > 256 {
		return false
	}
	for index := 0; index < len(value); index++ {
		char := value[index]
		if isASCIIDigit(char) || isASCIIAlpha(char) {
			continue
		}
		switch char {
		case '-', '.', '_', '%', '+', '=', '*', '@', '~':
		default:
			return false
		}
	}
	return true
}

func cutString(value, separator string) (string, string, bool) {
	for index := 0; index+len(separator) <= len(value); index++ {
		if value[index:index+len(separator)] == separator {
			return value[:index], value[index+len(separator):], true
		}
	}
	return value, "", false
}
