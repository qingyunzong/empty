package sigcodec

import (
	"bytes"
)

// parseMegaco decodes the text Megaco/H.248 encoding described by RFC 3525
// (the document reclassified by RFC 5125). The parser is intentionally
// audit-oriented: it validates framing-critical constraints and extracts
// transaction identifiers without building the full H.248 value tree.
func parseMegaco(raw []byte) (*Frame, error) {
	if err := checkMegacoBraces(raw); err != nil {
		return nil, err
	}

	frame := &Frame{
		Protocol: ProtocolMegaco,
		Raw:      raw,
	}

	firstContent, _, found := lineEnd(raw, 0)
	if found {
		firstLine := raw[:firstContent]
		if versionToken, _ := nextToken(firstLine, 0); len(versionToken) > 0 {
			frame.Version = string(versionToken)
		}
	} else if len(raw) > 0 {
		if versionToken, _ := nextToken(raw, 0); len(versionToken) > 0 {
			frame.Version = string(versionToken)
		}
	}
	transactions, direction, command, err := extractMegacoTransactions(raw)
	if err != nil {
		return nil, err
	}
	frame.Transactions = transactions
	if len(transactions) > 0 {
		frame.TransactionID = transactions[0].ID
		frame.HasTransactionID = true
	}
	frame.Direction = direction
	frame.Command = command

	return frame, nil
}

// extractMegacoTransactions scans outside quoted strings and comments. It
// understands the common pretty and compact contextual forms:
//
//	Transaction = 9998 { ... }
//	Transaction 50001 { ... }
//	Reply = { Transaction 50001 { ... } }
//	T=9998
func extractMegacoTransactions(data []byte) ([]Transaction, Direction, string, error) {
	var transactions []Transaction
	direction := DirectionUnknown
	command := ""
	depth := 0
	txContext := false
	txAfterEquals := false
	sawTransactionKeyword := false

	for offset := 0; offset < len(data); {
		c := data[offset]

		if c == ' ' || c == '\t' || c == '\r' || c == '\n' {
			offset++
			continue
		}
		if c == '/' && offset+1 < len(data) && data[offset+1] == '*' {
			end := bytes.Index(data[offset+2:], []byte("*/"))
			if end < 0 {
				break
			}
			offset += 2 + end + 2
			continue
		}
		if c == '"' {
			offset++
			for offset < len(data) {
				if data[offset] == '\\' && offset+1 < len(data) {
					offset += 2
					continue
				}
				if data[offset] == '"' {
					offset++
					break
				}
				offset++
			}
			continue
		}

		tokenStart := offset
		switch {
		case isMegacoWordStart(c):
			for offset < len(data) && isMegacoWordChar(data[offset]) {
				offset++
			}
			word := data[tokenStart:offset]
			if equalFoldASCII([]byte("reply"), word) && depth == 0 {
				direction = DirectionResponse
				command = "Reply"
			}
			if equalFoldASCII([]byte("transaction"), word) || equalFoldASCII([]byte("t"), word) {
				txContext = true
				txAfterEquals = false
				sawTransactionKeyword = true
				if command == "" {
					command = "Transaction"
				}
				if direction == DirectionUnknown {
					direction = DirectionRequest
				}
			} else if txContext {
				txContext = false
				txAfterEquals = false
			}
		case c >= '0' && c <= '9':
			for offset < len(data) && data[offset] >= '0' && data[offset] <= '9' {
				offset++
			}
			number := data[tokenStart:offset]
			if txContext {
				id, ok := parseUint32Decimal(number)
				line := bytes.Count(data[:tokenStart], []byte{'\n'}) + 1
				if !ok {
					return nil, direction, command, decodeError(
						ErrInvalidTransactionID, ProtocolMegaco, line, tokenStart,
						"Megaco transaction number "+string(number)+" is outside uint32",
					)
				}
				keyword := "Transaction"
				if txAfterEquals {
					keyword = "Transaction ="
				}
				transactions = append(transactions, Transaction{
					ID:      id,
					Line:    line,
					Offset:  tokenStart,
					Keyword: keyword,
				})
				txContext = false
				txAfterEquals = false
			}
		default:
			switch c {
			case '{':
				depth++
				txContext = false
				txAfterEquals = false
			case '}':
				if depth > 0 {
					depth--
				}
				txContext = false
				txAfterEquals = false
			case '=':
				if txContext {
					txAfterEquals = true
				}
			default:
				// Commas, semicolons, brackets and colons separate tokens.
				if c != ' ' {
					txContext = false
					txAfterEquals = false
				}
			}
			offset++
		}
	}

	if direction == DirectionRequest && !sawTransactionKeyword && command == "" {
		direction = DirectionUnknown
	}
	return transactions, direction, command, nil
}

func isMegacoWordStart(c byte) bool {
	return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_'
}

func isMegacoWordChar(c byte) bool {
	return isMegacoWordStart(c) || (c >= '0' && c <= '9') || c == '-'
}
