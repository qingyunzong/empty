package sigcodec

import (
	"bytes"
	"fmt"
	"strconv"
)

type physicalLine struct {
	start      int
	contentEnd int
	end        int
}

func scanPhysicalLines(data []byte) []physicalLine {
	lines := make([]physicalLine, 0, 16)
	cursor := 0
	for cursor < len(data) {
		contentEnd, end, found := lineEnd(data, cursor)
		if !found {
			lines = append(lines, physicalLine{start: cursor, contentEnd: len(data), end: len(data)})
			break
		}
		lines = append(lines, physicalLine{start: cursor, contentEnd: contentEnd, end: end})
		cursor = end
	}
	return lines
}

// ParseMGCP decodes one complete RFC 3435 MGCP request or response message.
func ParseMGCP(data []byte) (*Frame, error) {
	if len(data) == 0 {
		return nil, decodeError(ErrInvalidMessage, ProtocolMGCP, 0, 0, "empty MGCP message")
	}
	if len(data) > DefaultMaxMessageSize {
		return nil, tooLargeError(ProtocolMGCP, len(data))
	}
	raw := make([]byte, len(data))
	copy(raw, data)
	return parseMGCP(raw)
}

func parseMGCP(raw []byte) (*Frame, error) {
	lines := scanPhysicalLines(raw)
	if len(lines) == 0 {
		return nil, decodeError(ErrInvalidMessage, ProtocolMGCP, 0, 0, "missing start line")
	}

	startLine := lines[0]
	startContent := raw[startLine.start:startLine.contentEnd]
	fields := bytes.Fields(startContent)
	if len(fields) < 2 {
		return nil, decodeError(
			ErrInvalidMessage, ProtocolMGCP, 1, startLine.start,
			"MGCP start line requires at least a command/code and transaction ID",
		)
	}

	frame := &Frame{Protocol: ProtocolMGCP, Raw: raw}

	if len(fields[0]) == 3 && allDigits(fields[0]) {
		code, ok := parseUint32Decimal(fields[0])
		if !ok || code < 100 || code > 999 {
			return nil, decodeError(ErrInvalidMessage, ProtocolMGCP, 1, startLine.start, "invalid MGCP response code")
		}
		transactionID, err := parseMGCPTransactionID(fields[1], 1, startLine.start+tokenOffset(startContent, fields[1]))
		if err != nil {
			return nil, err
		}
		frame.Direction = DirectionResponse
		frame.Code = int(code)
		frame.TransactionID = transactionID
		frame.HasTransactionID = true
		frame.Transactions = []Transaction{{
			ID:      transactionID,
			Line:    1,
			Offset:  startLine.start + tokenOffset(startContent, fields[1]),
			Keyword: "Response",
		}}
		if len(fields) > 2 {
			frame.Reason = string(bytes.TrimSpace(bytes.Join(fields[2:], []byte(" "))))
		}
	} else {
		if len(fields) < 4 {
			return nil, decodeError(
				ErrInvalidMessage, ProtocolMGCP, 1, startLine.start,
				"MGCP request line requires verb, transaction ID, endpoint and version",
			)
		}
		transactionID, err := parseMGCPTransactionID(fields[1], 1, startLine.start+tokenOffset(startContent, fields[1]))
		if err != nil {
			return nil, err
		}
		version := fields[3]
		if len(version) < 5 || !equalFoldASCII([]byte("MGCP/"), version[:5]) {
			return nil, decodeError(
				ErrInvalidMessage, ProtocolMGCP, 1, startLine.start,
				"missing MGCP/version token in request line",
			)
		}
		frame.Direction = DirectionRequest
		frame.Command = string(fields[0])
		frame.TransactionID = transactionID
		frame.HasTransactionID = true
		frame.Version = string(version)
		frame.Endpoint = string(fields[2])
		frame.Transactions = []Transaction{{
			ID:      transactionID,
			Line:    1,
			Offset:  startLine.start + tokenOffset(startContent, fields[1]),
			Keyword: frame.Command,
		}}
	}

	for index := 1; index < len(lines); index++ {
		line := lines[index]
		lineNumber := index + 1
		content := raw[line.start:line.contentEnd]

		if len(content) == 0 {
			frame.Body = raw[line.end:]
			break
		}

		colon := bytes.IndexByte(content, ':')
		if colon < 0 {
			return nil, decodeError(
				ErrMissingColon, ProtocolMGCP, lineNumber, line.start,
				fmt.Sprintf("line %d %q has no colon parameter delimiter", lineNumber, string(content)),
			)
		}

		name := content[:colon]
		if len(name) == 0 || bytes.ContainsAny(name, " \t") || !validMGCPParameterName(name) {
			return nil, decodeError(
				ErrInvalidMessage, ProtocolMGCP, lineNumber, line.start,
				fmt.Sprintf("invalid MGCP parameter name %q", string(name)),
			)
		}
		value := bytes.TrimSpace(content[colon+1:])
		frame.Parameters = append(frame.Parameters, Parameter{
			Name:  string(name),
			Value: string(value),
			Line:  lineNumber,
		})
	}

	return frame, nil
}

func parseMGCPTransactionID(token []byte, line, offset int) (uint32, error) {
	id, ok := parseUint32Decimal(token)
	if !ok {
		return 0, decodeError(
			ErrInvalidTransactionID, ProtocolMGCP, line, offset,
			"MGCP transaction identifier "+string(token)+" is not a uint32 decimal number",
		)
	}
	return id, nil
}

func tokenOffset(line, token []byte) int {
	index := bytes.Index(line, token)
	if index < 0 {
		return 0
	}
	return index
}

func validMGCPParameterName(name []byte) bool {
	if len(name) == 0 || len(name) > 128 {
		return false
	}
	for _, c := range name {
		switch {
		case c >= 'a' && c <= 'z':
		case c >= 'A' && c <= 'Z':
		case c >= '0' && c <= '9':
		case c == '-' || c == '.' || c == '_':
		default:
			return false
		}
	}
	return true
}

// NewMGCPRequest builds a structurally valid MGCP request Frame for encoding.
func NewMGCPRequest(command string, transactionID uint32, endpoint string) *Frame {
	return &Frame{
		Protocol:         ProtocolMGCP,
		Direction:        DirectionRequest,
		Command:          command,
		TransactionID:    transactionID,
		HasTransactionID: true,
		Version:          "MGCP/1.0",
		Endpoint:         endpoint,
	}
}

// NewMGCPResponse builds a structurally valid MGCP response Frame for encoding.
func NewMGCPResponse(code int, transactionID uint32, reason string) *Frame {
	return &Frame{
		Protocol:         ProtocolMGCP,
		Direction:        DirectionResponse,
		Code:             code,
		TransactionID:    transactionID,
		HasTransactionID: true,
		Reason:           reason,
	}
}

// AddParameter appends a colon-delimited MGCP parameter to a Frame.
func (f *Frame) AddParameter(name, value string) *Frame {
	if f == nil {
		return nil
	}
	f.Parameters = append(f.Parameters, Parameter{Name: name, Value: value})
	return f
}

// EncodeMGCP serializes a structured MGCP frame. Parsed frames normally use
// Frame.Raw through EncodeFrame; this helper is for frames constructed by the
// caller or by NewMGCPRequest/NewMGCPResponse.
func EncodeMGCP(frame *Frame) ([]byte, error) {
	if frame == nil || frame.Protocol != ProtocolMGCP {
		return nil, decodeError(ErrInvalidMessage, ProtocolMGCP, 0, 0, "not an MGCP frame")
	}
	return encodeMGCP(frame)
}

func encodeMGCP(frame *Frame) ([]byte, error) {
	var payload bytes.Buffer
	payload.Grow(128 + len(frame.Parameters)*32 + len(frame.Body))

	if frame.Code >= 100 && frame.Code <= 999 {
		payload.WriteString(strconv.Itoa(frame.Code))
		payload.WriteByte(' ')
		payload.WriteString(strconv.FormatUint(uint64(frame.TransactionID), 10))
		if frame.Reason != "" {
			payload.WriteByte(' ')
			payload.WriteString(frame.Reason)
		}
		payload.WriteString("\r\n")
	} else if frame.Command != "" {
		if !frame.HasTransactionID {
			return nil, decodeError(ErrInvalidMessage, ProtocolMGCP, 1, 0, "MGCP request requires transaction ID")
		}
		version := frame.Version
		if version == "" {
			version = "MGCP/1.0"
		}
		if frame.Endpoint == "" {
			return nil, decodeError(ErrInvalidMessage, ProtocolMGCP, 1, 0, "MGCP request requires endpoint")
		}
		payload.WriteString(frame.Command)
		payload.WriteByte(' ')
		payload.WriteString(strconv.FormatUint(uint64(frame.TransactionID), 10))
		payload.WriteByte(' ')
		payload.WriteString(frame.Endpoint)
		payload.WriteByte(' ')
		payload.WriteString(version)
		payload.WriteString("\r\n")
	} else {
		return nil, decodeError(ErrInvalidMessage, ProtocolMGCP, 1, 0, "MGCP frame needs response code or request command")
	}

	for _, parameter := range frame.Parameters {
		if parameter.Name == "" || !validMGCPParameterName([]byte(parameter.Name)) {
			return nil, decodeError(ErrInvalidMessage, ProtocolMGCP, parameter.Line, 0, "invalid parameter name")
		}
		payload.WriteString(parameter.Name)
		payload.WriteByte(':')
		if parameter.Value != "" {
			payload.WriteByte(' ')
			payload.WriteString(parameter.Value)
		}
		payload.WriteString("\r\n")
	}

	if len(frame.Body) > 0 {
		payload.WriteString("\r\n")
		payload.Write(frame.Body)
		if frame.Body[len(frame.Body)-1] != '\n' {
			payload.WriteString("\r\n")
		}
	}

	return payload.Bytes(), nil
}
