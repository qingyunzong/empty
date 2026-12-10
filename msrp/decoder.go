package msrp

import "bytes"

type Decoder struct {
	limits   Limits
	buf      []byte
	phase    decoderPhase
	frame    *Frame
	bodyNeed int
	endNeed  int
	err      error
}

type decoderPhase int

const (
	phaseHeader decoderPhase = iota
	phaseBody
	phaseEnd
)

func NewDecoder(limits Limits) *Decoder {
	if limits.MaxHeaderBytes <= 0 {
		limits.MaxHeaderBytes = defaultMaxHeader
	}
	if limits.MaxBodyBytes <= 0 {
		limits.MaxBodyBytes = MaxSessionMemory - reserveMemory
	}
	if limits.MaxSessionBytes <= 0 {
		limits.MaxSessionBytes = MaxSessionMemory
	}
	if limits.MaxBufferBytes <= 0 {
		limits.MaxBufferBytes = limits.MaxSessionBytes - 2048
	}
	return &Decoder{limits: limits, phase: phaseHeader}
}

func (d *Decoder) Feed(input []byte) ([]*Frame, error) {
	if d.err != nil {
		return nil, d.err
	}
	if len(input) > 0 {
		if len(input) > d.limits.MaxBufferBytes || len(d.buf) > d.limits.MaxBufferBytes-len(input) {
			d.err = ErrInputTooLarge
			return nil, d.err
		}
		d.buf = append(d.buf, input...)
	}

	var frames []*Frame
	for len(d.buf) > 0 {
		switch d.phase {
		case phaseHeader:
			index := bytes.Index(d.buf, headerTerminator)
			if index < 0 {
				if len(d.buf) > d.limits.MaxHeaderBytes {
					d.err = ErrHeaderTooLarge
					return nil, d.err
				}
				return frames, nil
			}
			block := d.buf[:index]
			d.buf = d.buf[index+4:]
			frame, bodyNeed, err := parseHeaderBlock(block, d.limits)
			if err != nil {
				d.err = err
				return nil, d.err
			}
			d.frame = frame
			d.bodyNeed = bodyNeed
			d.endNeed = len(hyphens) + len(frame.TransactionID) + 3
			d.phase = phaseBody
			if bodyNeed > 0 && cap(d.buf) < bodyNeed+d.endNeed {
				desiredCapacity := bodyNeed + d.endNeed
				grown := make([]byte, len(d.buf), desiredCapacity)
				copy(grown, d.buf)
				d.buf = grown
			}

		case phaseBody:
			if len(d.buf) < d.bodyNeed {
				return frames, nil
			}
			if d.bodyNeed > 0 {
				d.frame.Body = append([]byte(nil), d.buf[:d.bodyNeed]...)
				d.buf = d.buf[d.bodyNeed:]
			}
			d.phase = phaseEnd

		case phaseEnd:
			if len(d.buf) < d.endNeed {
				return frames, nil
			}
			endLine := d.buf[:d.endNeed]
			if err := validateEndLine(endLine, d.frame.TransactionID); err != nil {
				d.err = err
				return nil, d.err
			}
			d.frame.EndFlag = endLine[len(hyphens)+len(d.frame.TransactionID)]
			d.buf = d.buf[d.endNeed:]
			frames = append(frames, d.frame)
			d.frame = nil
			d.bodyNeed = 0
			d.endNeed = 0
			d.phase = phaseHeader
		}
	}
	return frames, nil
}

func (d *Decoder) Err() error {
	return d.err
}

func (d *Decoder) Reset() {
	if cap(d.buf) > d.limits.MaxBufferBytes {
		d.buf = nil
	} else {
		d.buf = d.buf[:0]
	}
	d.phase = phaseHeader
	d.frame = nil
	d.bodyNeed = 0
	d.endNeed = 0
	d.err = nil
}

func parseHeaderBlock(block []byte, limits Limits) (*Frame, int, error) {
	if len(block) == 0 || len(block) > limits.MaxHeaderBytes {
		return nil, 0, ErrHeaderTooLarge
	}
	frame := &Frame{Status: -1, Headers: make([]Header, 0, 4)}
	first, rest, found := bytes.Cut(block, []byte{'\r', '\n'})
	if !found {
		return nil, 0, ErrInvalidFrame
	}
	if err := parseStartLine(first, frame); err != nil {
		return nil, 0, err
	}

	var hasByteRange bool
	for len(rest) > 0 {
		var line []byte
		line, rest, _ = bytes.Cut(rest, []byte{'\r', '\n'})
		name, value, err := parseHeaderLine(line)
		if err != nil {
			return nil, 0, err
		}
		if equalFold(name, "Byte-Range") {
			if hasByteRange {
				return nil, 0, ErrInvalidByteRange
			}
			hasByteRange = true
			byteRange, _, err := parseByteRange(value, limits)
			if err != nil {
				return nil, 0, err
			}
			frame.ByteRange = byteRange
		}
		frame.Headers = append(frame.Headers, Header{Name: name, Value: value})
	}

	bodyNeed := 0
	if frame.ByteRange != nil {
		bodyNeed = frame.ByteRange.End - frame.ByteRange.Start + 1
		if bodyNeed < 0 {
			return nil, 0, ErrInvalidByteRange
		}
	}
	return frame, bodyNeed, nil
}

func parseStartLine(line []byte, frame *Frame) error {
	parts := splitStartLine(line)
	if len(parts) < 3 || !bytes.Equal(parts[0], []byte("MSRP")) {
		return ErrInvalidFrame
	}
	transaction := string(parts[1])
	if !validTransactionID(transaction) {
		return ErrInvalidTransactionID
	}
	frame.TransactionID = transaction

	if status, ok := parseDecimal(parts[2]); ok {
		if len(parts[2]) != 3 || status < 100 || status > 599 {
			return ErrInvalidFrame
		}
		frame.Status = status
		frame.Reason = joinFields(parts[3:])
		return nil
	}

	method := string(parts[2])
	if len(parts) != 3 || !validToken(method) || method != upperASCII(method) {
		return ErrInvalidFrame
	}
	frame.Method = method
	return nil
}

func parseHeaderLine(line []byte) (string, string, error) {
	name, value, found := bytes.Cut(line, []byte{':'})
	if !found || len(name) == 0 || !validToken(string(name)) {
		return "", "", ErrInvalidHeader
	}
	if len(value) == 0 || value[0] != ' ' {
		return "", "", ErrInvalidHeader
	}
	text := string(value[1:])
	if len(text) == 0 || !validTextString(text) {
		return "", "", ErrInvalidHeader
	}
	return string(name), text, nil
}

func parseByteRange(value string, limits Limits) (*ByteRange, int, error) {
	rangePart, totalPart, found := cutString(value, "/")
	if !found {
		return nil, 0, ErrInvalidByteRange
	}
	startPart, endPart, found := cutString(rangePart, "-")
	if !found {
		return nil, 0, ErrInvalidByteRange
	}
	if startPart == "*" || endPart == "*" || totalPart == "*" {
		return nil, 0, ErrWildcardByteRange
	}
	start, err := parsePositiveDecimal(startPart)
	if err != nil {
		return nil, 0, ErrInvalidByteRange
	}
	end, err := parseSignedDecimal(endPart)
	if err != nil {
		return nil, 0, ErrInvalidByteRange
	}
	total, err := parseSignedDecimal(totalPart)
	if err != nil {
		return nil, 0, ErrInvalidByteRange
	}
	if total < 0 || start < 1 || end > total {
		return nil, 0, ErrInvalidByteRange
	}

	bodyNeed := 0
	if total == 0 {
		if start != 1 || end != 0 {
			return nil, 0, ErrInvalidByteRange
		}
	} else {
		if end < start {
			return nil, 0, ErrInvalidByteRange
		}
		bodyNeed = end - start + 1
	}
	if bodyNeed > limits.MaxBodyBytes || end > limits.MaxBodyBytes || total > limits.MaxSessionBytes {
		return nil, 0, ErrBodyTooLarge
	}
	return &ByteRange{Start: start, End: end, Total: total}, bodyNeed, nil
}

func validateEndLine(line []byte, transaction string) error {
	if !bytes.HasPrefix(line, []byte(hyphens)) {
		return ErrInvalidEndSentinel
	}
	position := len(hyphens)
	if !bytes.HasPrefix(line[position:], []byte(transaction)) {
		return ErrInvalidEndSentinel
	}
	position += len(transaction)
	if len(line) != position+3 || (line[position] != '$' && line[position] != '#' && line[position] != '+') {
		return ErrInvalidEndSentinel
	}
	if line[position+1] != '\r' || line[position+2] != '\n' {
		return ErrInvalidEndSentinel
	}
	return nil
}

func parsePositiveDecimal(value string) (int, error) {
	if value == "" || len(value) > 10 {
		return 0, ErrInvalidByteRange
	}
	number, ok := parseDecimalString(value)
	if !ok || number < 1 {
		return 0, ErrInvalidByteRange
	}
	return number, nil
}

func parseSignedDecimal(value string) (int, error) {
	if value == "" || len(value) > 10 {
		return 0, ErrInvalidByteRange
	}
	number, ok := parseDecimalString(value)
	if !ok {
		return 0, ErrInvalidByteRange
	}
	return number, nil
}

func parseDecimal(value []byte) (int, bool) {
	if len(value) == 0 || len(value) > 9 {
		return 0, false
	}
	number := 0
	for _, char := range value {
		if !isASCIIDigit(char) {
			return 0, false
		}
		number = number*10 + int(char-'0')
	}
	return number, true
}

func parseDecimalString(value string) (int, bool) {
	if len(value) == 0 || len(value) > 9 {
		return 0, false
	}
	if len(value) > 1 && value[0] == '0' {
		return 0, false
	}
	number := 0
	for index := 0; index < len(value); index++ {
		char := value[index]
		if !isASCIIDigit(char) {
			return 0, false
		}
		number = number*10 + int(char-'0')
	}
	return number, true
}

func splitStartLine(line []byte) [][]byte {
	var fields [][]byte
	if capacity := bytes.Count(line, []byte{' '}) + 1; capacity <= 8 {
		storage := make([][]byte, 0, capacity)
		fields = storage
	}
	for len(line) > 0 {
		index := bytes.IndexByte(line, ' ')
		if index < 0 {
			fields = append(fields, line)
			return fields
		}
		fields = append(fields, line[:index])
		line = line[index+1:]
	}
	return fields
}

func joinFields(fields [][]byte) string {
	if len(fields) == 0 {
		return ""
	}
	total := len(fields) - 1
	for _, field := range fields {
		total += len(field)
	}
	buffer := make([]byte, 0, total)
	for index, field := range fields {
		if index > 0 {
			buffer = append(buffer, ' ')
		}
		buffer = append(buffer, field...)
	}
	return string(buffer)
}
