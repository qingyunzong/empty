package sigcodec

import (
	"bytes"
	"math"
)

var dotSeparator = []byte(".")

// lineEnd returns the content end and the offset immediately after the line
// ending beginning at start. It accepts CRLF, LF, and bare CR.
func lineEnd(data []byte, start int) (contentEnd, end int, found bool) {
	for i := start; i < len(data); i++ {
		switch data[i] {
		case '\n':
			contentEnd = i
			if i > start && data[i-1] == '\r' {
				contentEnd = i - 1
			}
			return contentEnd, i + 1, true
		case '\r':
			contentEnd = i
			end = i + 1
			if i+1 < len(data) && data[i+1] == '\n' {
				end = i + 2
			}
			return contentEnd, end, true
		}
	}
	return len(data), len(data), false
}

func nextToken(line []byte, start int) (token []byte, next int) {
	i := start
	for i < len(line) && (line[i] == ' ' || line[i] == '\t') {
		i++
	}
	begin := i
	for i < len(line) && line[i] != ' ' && line[i] != '\t' {
		i++
	}
	return line[begin:i], i
}

func allDigits(token []byte) bool {
	if len(token) == 0 {
		return false
	}
	for _, c := range token {
		if c < '0' || c > '9' {
			return false
		}
	}
	return true
}

// parseUint32Decimal parses a decimal transaction identifier. The empty token
// and values above math.MaxUint32 are rejected without using strconv in hot
// paths.
func parseUint32Decimal(token []byte) (uint32, bool) {
	if !allDigits(token) {
		return 0, false
	}
	var value uint64
	for _, c := range token {
		value = value*10 + uint64(c-'0')
		if value > math.MaxUint32 {
			return 0, false
		}
	}
	return uint32(value), true
}

func equalFoldASCII(prefix, candidate []byte) bool {
	if len(candidate) < len(prefix) {
		return false
	}
	for i := range prefix {
		a := prefix[i]
		b := candidate[i]
		if a >= 'A' && a <= 'Z' {
			a += 'a' - 'A'
		}
		if b >= 'A' && b <= 'Z' {
			b += 'a' - 'A'
		}
		if a != b {
			return false
		}
	}
	return true
}

func hasPrefixFold(line, prefix []byte) bool {
	return equalFoldASCII(prefix, bytes.TrimLeft(line, " \t"))
}

// isMGCPFirstLine recognizes the two RFC 3435 start-line forms without
// allocating fields:
//
//	Verb TransactionID Endpoint MGCP/version
//	Code TransactionID [ResponseString]
func isMGCPFirstLine(line []byte) bool {
	first, next := nextToken(line, 0)
	if len(first) == 3 && allDigits(first) {
		second, _ := nextToken(line, next)
		return allDigits(second)
	}
	if len(first) < 2 {
		return false
	}
	for _, c := range first {
		if !(c >= 'A' && c <= 'Z') {
			return false
		}
	}
	return lastTokenHasPrefixFold(line, []byte("MGCP/"))
}

func isMegacoFirstLine(line []byte) bool {
	return hasPrefixFold(line, []byte("MEGACO/"))
}

func isProtocolStartLine(line []byte) Protocol {
	if isMegacoFirstLine(line) {
		return ProtocolMegaco
	}
	if isMGCPFirstLine(line) {
		return ProtocolMGCP
	}
	return ProtocolAuto
}

func lastTokenHasPrefixFold(line, prefix []byte) bool {
	last := []byte(nil)
	pos := 0
	for {
		token, next := nextToken(line, pos)
		if len(token) == 0 {
			break
		}
		last = token
		pos = next
	}
	return equalFoldASCII(prefix, last)
}

func detectProtocol(data []byte) Protocol {
	if hasPrefixFold(data, []byte("MEGACO/")) {
		return ProtocolMegaco
	}
	content, _, found := lineEnd(data, 0)
	first := data[:content]
	if !found {
		first = data
	}
	if isMegacoFirstLine(first) {
		return ProtocolMegaco
	}
	if isMGCPFirstLine(first) {
		return ProtocolMGCP
	}
	return ProtocolAuto
}

type braceState uint8

const (
	braceNormal braceState = iota
	braceString
	braceBlockComment
)

// braceScan tracks nesting while ignoring braces inside quoted strings and
// C-style comments. It returns the offset immediately after the matching
// closing brace when one complete balanced group is available.
func braceScan(data []byte, maxMessageSize int, eof bool) (end int, complete bool, err error) {
	depth := 0
	opened := false
	state := braceNormal

	for i := 0; i < len(data); i++ {
		c := data[i]
		switch state {
		case braceString:
			if c == '\\' && i+1 < len(data) {
				i++
				continue
			}
			if c == '"' {
				state = braceNormal
			}
			continue
		case braceBlockComment:
			if c == '*' && i+1 < len(data) && data[i+1] == '/' {
				state = braceNormal
				i++
			}
			continue
		}

		switch c {
		case '"':
			state = braceString
		case '/':
			if i+1 < len(data) && data[i+1] == '*' {
				state = braceBlockComment
				i++
			}
		case '{':
			depth++
			opened = true
		case '}':
			depth--
			if depth < 0 {
				return 0, false, decodeError(
					ErrUnbalancedBraces, ProtocolMegaco, 0, i,
					"unexpected closing brace",
				)
			}
			if depth == 0 && opened {
				end = i + 1
				completeEnd, ready := consumeBraceLineEnd(data, end, eof)
				if !ready {
					return 0, false, nil
				}
				end = completeEnd
				if end > maxMessageSize {
					return 0, false, decodeError(
						ErrMessageTooLarge, ProtocolMegaco, 0, end,
						"balanced Megaco frame exceeds limit",
					)
				}
				return end, true, nil
			}
		}
	}

	if len(data) > maxMessageSize && !complete {
		return 0, false, decodeError(
			ErrMessageTooLarge, ProtocolMegaco, 0, len(data),
			"Megaco frame exceeds limit before brace close",
		)
	}
	if eof {
		if state != braceNormal || depth != 0 || (opened && depth != 0) {
			return 0, false, decodeError(
				ErrUnbalancedBraces, ProtocolMegaco, 0, len(data),
				"Megaco brace group is not closed",
			)
		}
		if opened {
			return len(data), true, nil
		}
		return len(data), true, nil
	}
	return 0, false, nil
}

func consumeBraceLineEnd(data []byte, end int, eof bool) (int, bool) {
	if end >= len(data) {
		return end, eof
	}
	switch data[end] {
	case '\n':
		return end + 1, true
	case '\r':
		if end+1 < len(data) && data[end+1] == '\n' {
			return end + 2, true
		}
		if end+1 == len(data) && !eof {
			return end, false
		}
		return end + 1, true
	default:
		return end, true
	}
}

// checkMegacoBraces validates every brace in one complete message, including
// an extra closing brace that follows an already balanced inner group.
func checkMegacoBraces(data []byte) error {
	depth := 0
	state := braceNormal
	for i := 0; i < len(data); i++ {
		c := data[i]
		switch state {
		case braceString:
			if c == '\\' && i+1 < len(data) {
				i++
				continue
			}
			if c == '"' {
				state = braceNormal
			}
			continue
		case braceBlockComment:
			if c == '*' && i+1 < len(data) && data[i+1] == '/' {
				state = braceNormal
				i++
			}
			continue
		}

		switch c {
		case '"':
			state = braceString
		case '/':
			if i+1 < len(data) && data[i+1] == '*' {
				state = braceBlockComment
				i++
			}
		case '{':
			depth++
		case '}':
			depth--
			if depth < 0 {
				return decodeError(ErrUnbalancedBraces, ProtocolMegaco, 0, i, "unexpected closing brace")
			}
		}
	}
	if state != braceNormal || depth != 0 {
		return decodeError(ErrUnbalancedBraces, ProtocolMegaco, 0, len(data), "brace nesting is not balanced")
	}
	return nil
}
