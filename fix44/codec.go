package fix44

import (
	"bytes"
	"strconv"
)

const (
	checksumTagPrefix = "10="
	checksumFieldLen  = len(checksumTagPrefix) + 3 + 1 // 10= + three digits + SOH
)

const maxInt = int(^uint(0) >> 1)

// Checksum returns the FIX modulo-256 checksum of data. Adding bytes as uint8
// automatically performs modulo 256 arithmetic.
func Checksum(data []byte) byte {
	var sum byte
	for _, value := range data {
		sum += value
	}
	return sum
}

// Decode parses and strictly validates one complete FIX frame. The returned
// Message owns its Raw and field bytes; Decode does not retain frame.
func Decode(frame []byte, opts ...Option) (*Message, error) {
	cfg := defaultConfig()
	for _, option := range opts {
		option(&cfg)
	}
	return decodeFrame(frame, &cfg)
}

func decodeFrame(frame []byte, cfg *config) (*Message, error) {
	if len(frame) == 0 {
		return nil, truncatedError(0, "empty FIX frame")
	}

	// One owned copy makes Message.Field values safe after the caller reuses
	// the input slice and gives every returned message independent storage.
	raw := make([]byte, len(frame))
	copy(raw, frame)

	beginString, lengthPos, err := parseBeginString(raw, cfg)
	if err != nil {
		return nil, err
	}

	bodyStart, bodyLength, err := parseBodyLength(raw, lengthPos, cfg.maxBodyLength)
	if err != nil {
		return nil, err
	}

	checksumStart, err := checksumPosition(raw, bodyStart, bodyLength, cfg.maxBodyLength)
	if err != nil {
		return nil, err
	}

	if !bytes.HasPrefix(raw[checksumStart:], []byte(checksumTagPrefix)) {
		return nil, protocolError(CodeChecksumPosition, checksumStart, 10,
			"tag 9 length does not place 10= at the expected offset")
	}
	if !allDigits(raw[checksumStart+3:checksumStart+6]) || raw[checksumStart+6] != SOH {
		return nil, protocolError(CodeInvalidChecksum, checksumStart+3, 10,
			"tag 10 must contain exactly three decimal digits followed by SOH")
	}
	checksumValue, err := parseDecimal(raw[checksumStart+3 : checksumStart+6])
	if err != nil || checksumValue > 255 {
		return nil, protocolError(CodeInvalidChecksum, checksumStart+3, 10,
			"tag 10 must be a checksum in 0..255")
	}

	frameEnd := checksumStart + checksumFieldLen
	if frameEnd != len(raw) {
		return nil, protocolError(CodeTrailingData, frameEnd, 0,
			"strict Decode expects exactly one frame and no trailing bytes")
	}

	if cfg.validateChecksum {
		actual := int(Checksum(raw[:checksumStart]))
		if actual != checksumValue {
			return nil, &ProtocolError{
				Code:   CodeChecksumMismatch,
				Offset: checksumStart + 3,
				Tag:    10,
				Detail: "computed " + strconv.Itoa(actual) + ", declared " + strconv.Itoa(checksumValue),
				Err:    ErrChecksum,
			}
		}
	}

	fields, err := parseBodyFields(raw[bodyStart:checksumStart])
	if err != nil {
		return nil, err
	}

	return &Message{
		BeginString: beginString,
		BodyLength:  bodyLength,
		Checksum:    checksumValue,
		Fields:      fields,
		Raw:         raw,
	}, nil
}

func parseBeginString(raw []byte, cfg *config) (string, int, error) {
	if bytes.HasPrefix(raw, []byte(BeginPrefix)) {
		if _, ok := cfg.allowedBegin[BeginStringFIX44]; !ok {
			return "", 0, protocolError(CodeInvalidBeginString, 0, 8,
				"unsupported BeginString "+strconv.Quote(BeginStringFIX44))
		}
		return BeginStringFIX44, len(BeginPrefix), nil
	}
	if bytes.HasPrefix(raw, []byte("8=")) {
		return parseBeginAt(raw, 0, cfg)
	}
	if cfg.requireBeginString {
		return "", 0, protocolError(CodeMissingBeginString, 0, 8,
			"missing canonical 8=FIX.4.4 SOH prefix")
	}

	if bytes.HasPrefix(raw, []byte("9=")) {
		return "", 0, nil
	}
	return "", 0, protocolError(CodeMissingBeginString, 0, 8,
		"expected 8=FIX.4.4 SOH prefix or a frame starting with tag 9")
}

func parseBeginAt(raw []byte, start int, cfg *config) (string, int, error) {
	if start+2 > len(raw) || raw[start] != '8' || raw[start+1] != '=' {
		return "", 0, protocolError(CodeInvalidBeginString, start, 8, "expected tag 8=")
	}
	valueStart := start + 2
	sohRelative := bytes.IndexByte(raw[valueStart:], SOH)
	if sohRelative < 0 {
		return "", 0, truncatedError(len(raw), "BeginString is not terminated by SOH")
	}
	sohIndex := valueStart + sohRelative
	beginString := string(raw[valueStart:sohIndex])
	if _, ok := cfg.allowedBegin[beginString]; !ok {
		return "", 0, protocolError(CodeInvalidBeginString, start, 8,
			"unsupported BeginString "+strconv.Quote(beginString))
	}
	return beginString, sohIndex + 1, nil
}

func parseBodyLength(raw []byte, lengthPos, maxBodyLength int) (int, int, error) {
	if lengthPos+2 > len(raw) || raw[lengthPos] != '9' || raw[lengthPos+1] != '=' {
		return 0, 0, protocolError(CodeMissingBodyLength, lengthPos, 9, "expected tag 9=")
	}

	digitsStart := lengthPos + 2
	sohRelative := bytes.IndexByte(raw[digitsStart:], SOH)
	if sohRelative < 0 {
		return 0, 0, truncatedError(len(raw), "tag 9 value is not terminated by SOH")
	}

	digitsEnd := digitsStart + sohRelative
	if digitsEnd == digitsStart {
		return 0, 0, protocolError(CodeInvalidBodyLength, digitsStart, 9, "empty BodyLength")
	}
	bodyLength, err := parseDecimal(raw[digitsStart:digitsEnd])
	if err != nil {
		return 0, 0, protocolError(CodeInvalidBodyLength, digitsStart, 9, err.Error())
	}
	if bodyLength > maxBodyLength {
		return 0, 0, protocolError(CodeFrameTooLarge, digitsStart, 9,
			"BodyLength "+strconv.Itoa(bodyLength)+" exceeds limit "+strconv.Itoa(maxBodyLength))
	}

	bodyStart := digitsEnd + 1
	return bodyStart, bodyLength, nil
}

func checksumPosition(raw []byte, bodyStart, bodyLength, maxBodyLength int) (int, error) {
	if bodyLength > maxBodyLength || bodyLength > maxInt-bodyStart {
		return 0, protocolError(CodeFrameTooLarge, bodyStart, 9, "declared body length overflows frame offsets")
	}
	checksumStart := bodyStart + bodyLength
	if checksumStart > len(raw) || len(raw)-checksumStart < checksumFieldLen {
		return 0, protocolError(CodeLengthMismatch, checksumStart, 9,
			"tag 9 length does not leave a complete 10=NNN SOH checksum field")
	}
	return checksumStart, nil
}

func parseBodyFields(body []byte) ([]Field, error) {
	fields := make([]Field, 0, 16)
	for position := 0; position < len(body); {
		tagStart := position
		tagEnd := scanDigits(body, position)
		if tagEnd == tagStart || tagEnd >= len(body) || body[tagEnd] != '=' {
			return nil, protocolError(CodeInvalidField, position, 0, "expected numeric tag followed by '='")
		}
		tag, err := parseDecimal(body[tagStart:tagEnd])
		if err != nil || tag <= 0 {
			return nil, protocolError(CodeInvalidField, tagStart, 0, "invalid FIX tag")
		}
		valueStart := tagEnd + 1

		switch tag {
		case 95, 212:
			length, nextPosition, lengthValue, err := parseLengthDelimitedHeader(body, valueStart)
			if err != nil {
				return nil, err
			}
			dataTag := tag + 1
			data, nextPosition, err := parseLengthDelimitedData(body, nextPosition, dataTag, length)
			if err != nil {
				return nil, err
			}
			fields = append(fields, Field{Tag: tag, Value: lengthValue})
			fields = append(fields, Field{Tag: dataTag, Value: data})
			position = nextPosition
		case 96, 213:
			return nil, protocolError(CodeBinaryLength, valueStart, tag,
				"length-delimited data tag requires its preceding length tag (95/212)")
		default:
			sohRelative := bytes.IndexByte(body[valueStart:], SOH)
			if sohRelative < 0 {
				return nil, truncatedError(len(body), "field "+strconv.Itoa(tag)+" is not terminated by SOH")
			}
			valueEnd := valueStart + sohRelative
			fields = append(fields, Field{Tag: tag, Value: body[valueStart:valueEnd]})
			position = valueEnd + 1
		}
	}
	return fields, nil
}

func parseLengthDelimitedHeader(body []byte, valueStart int) (int, int, []byte, error) {
	sohRelative := bytes.IndexByte(body[valueStart:], SOH)
	if sohRelative < 0 {
		return 0, 0, nil, truncatedError(len(body), "length field is not terminated by SOH")
	}
	valueEnd := valueStart + sohRelative
	lengthValue := body[valueStart:valueEnd]
	if !allDigits(lengthValue) {
		return 0, 0, nil, protocolError(CodeBinaryLength, valueStart, 0, "binary length must be decimal digits")
	}
	length, err := parseDecimal(lengthValue)
	if err != nil {
		return 0, 0, nil, protocolError(CodeBinaryLength, valueStart, 0, err.Error())
	}
	return length, valueEnd + 1, lengthValue, nil
}

func parseLengthDelimitedData(body []byte, position, expectedTag, length int) ([]byte, int, error) {
	tagStart := position
	tagEnd := scanDigits(body, position)
	if tagEnd == tagStart || tagEnd >= len(body) || body[tagEnd] != '=' {
		return nil, 0, protocolError(CodeBinaryLength, position, expectedTag,
			"expected adjacent length-delimited data tag")
	}
	tag, err := parseDecimal(body[tagStart:tagEnd])
	if err != nil || tag != expectedTag {
		return nil, 0, protocolError(CodeBinaryLength, tagStart, expectedTag,
			"expected tag "+strconv.Itoa(expectedTag)+" immediately after length tag")
	}
	dataStart := tagEnd + 1
	dataEnd := dataStart + length
	if length > len(body)-dataStart {
		return nil, 0, protocolError(CodeBinaryLength, dataStart, expectedTag,
			"declared binary data extends beyond body")
	}
	if dataEnd >= len(body) || body[dataEnd] != SOH {
		return nil, 0, protocolError(CodeBinaryLength, dataEnd, expectedTag,
			"binary data must be followed immediately by SOH after its declared length")
	}
	return body[dataStart:dataEnd], dataEnd + 1, nil
}

// Encode serializes m as a canonical strict FIX 4.4 frame. Tag 9 and tag 10
// are recomputed; fields 8, 9 and 10 must not be present in m.Fields.
func Encode(m *Message, opts ...Option) ([]byte, error) {
	if m == nil {
		return nil, protocolError(CodeInvalid, -1, 0, "nil message")
	}
	cfg := defaultConfig()
	for _, option := range opts {
		option(&cfg)
	}

	beginString := m.BeginString
	if beginString == "" {
		beginString = BeginStringFIX44
	}
	if cfg.requireBeginString {
		if _, ok := cfg.allowedBegin[beginString]; !ok {
			return nil, protocolError(CodeInvalidBeginString, 0, 8,
				"unsupported BeginString "+strconv.Quote(beginString))
		}
	}

	body, err := encodeBody(m.Fields, cfg.maxBodyLength)
	if err != nil {
		return nil, err
	}
	if len(body) > cfg.maxBodyLength {
		return nil, protocolError(CodeFrameTooLarge, 0, 9, "encoded body exceeds limit")
	}

	prefix := make([]byte, 0, len(BeginPrefix)+len(beginString)+16+len(body))
	prefix = append(prefix, "8="...)
	prefix = append(prefix, beginString...)
	prefix = append(prefix, SOH)
	prefix = append(prefix, "9="...)
	prefix = strconv.AppendInt(prefix, int64(len(body)), 10)
	prefix = append(prefix, SOH)
	prefix = append(prefix, body...)

	checksum := Checksum(prefix)
	frame := make([]byte, 0, len(prefix)+checksumFieldLen)
	frame = append(frame, prefix...)
	frame = append(frame, checksumTagPrefix...)
	frame = appendChecksumDigits(frame, checksum)
	frame = append(frame, SOH)
	return frame, nil
}

func encodeBody(fields []Field, maxBodyLength int) ([]byte, error) {
	body := make([]byte, 0, len(fields)*12)
	for index := 0; index < len(fields); index++ {
		field := fields[index]
		if field.Tag <= 0 {
			return nil, protocolError(CodeInvalidField, -1, field.Tag, "tag must be positive")
		}
		if field.Tag == 8 || field.Tag == 9 || field.Tag == 10 {
			return nil, protocolError(CodeInvalidField, -1, field.Tag,
				"framing tags 8, 9 and 10 are generated by Encode")
		}

		switch field.Tag {
		case 95, 212:
			dataTag := field.Tag + 1
			if index+1 >= len(fields) || fields[index+1].Tag != dataTag {
				return nil, protocolError(CodeBinaryLength, -1, field.Tag,
					"length tag must be immediately followed by tag "+strconv.Itoa(dataTag))
			}
			declaredLength, err := parseDecimal(field.Value)
			if err != nil {
				return nil, protocolError(CodeBinaryLength, -1, field.Tag, "length must be decimal digits")
			}
			data := fields[index+1].Value
			if declaredLength != len(data) {
				return nil, protocolError(CodeBinaryLength, -1, field.Tag,
					"declared length "+strconv.Itoa(declaredLength)+" does not match data length "+strconv.Itoa(len(data)))
			}
			body = appendTag(body, field.Tag, strconv.AppendInt(nil, int64(declaredLength), 10))
			body = appendTag(body, dataTag, data)
			index++
		case 96, 213:
			return nil, protocolError(CodeBinaryLength, -1, field.Tag,
				"data tag requires preceding length tag 95 or 212")
		default:
			if bytes.IndexByte(field.Value, SOH) >= 0 {
				return nil, protocolError(CodeInvalidField, -1, field.Tag,
					"ordinary field value must not contain SOH; use a 95/96 binary pair")
			}
			body = appendTag(body, field.Tag, field.Value)
		}
		if len(body) > maxBodyLength {
			return nil, protocolError(CodeFrameTooLarge, len(body), field.Tag, "encoded body exceeds limit")
		}
	}
	return body, nil
}

func appendTag(dst []byte, tag int, value []byte) []byte {
	dst = strconv.AppendInt(dst, int64(tag), 10)
	dst = append(dst, '=')
	dst = append(dst, value...)
	return append(dst, SOH)
}

func appendChecksumDigits(dst []byte, checksum byte) []byte {
	return append(dst,
		byte('0'+checksum/100),
		byte('0'+(checksum/10)%10),
		byte('0'+checksum%10),
	)
}

func scanDigits(data []byte, start int) int {
	position := start
	for position < len(data) && data[position] >= '0' && data[position] <= '9' {
		position++
	}
	return position
}

func allDigits(data []byte) bool {
	for _, value := range data {
		if value < '0' || value > '9' {
			return false
		}
	}
	return len(data) > 0
}

func parseDecimal(data []byte) (int, error) {
	value := 0
	for _, digit := range data {
		if digit < '0' || digit > '9' {
			return 0, strconv.ErrSyntax
		}
		d := int(digit - '0')
		if value > (maxInt-d)/10 {
			return 0, strconv.ErrRange
		}
		value = value*10 + d
	}
	return value, nil
}
