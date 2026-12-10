package msrp

import (
	"bytes"
	"io"
	"strconv"
)

func MarshalFrame(frame *Frame) ([]byte, error) {
	var buffer bytes.Buffer
	if err := WriteFrame(&buffer, frame); err != nil {
		return nil, err
	}
	return buffer.Bytes(), nil
}

func WriteFrame(writer io.Writer, frame *Frame) error {
	if err := validateFrame(frame); err != nil {
		return err
	}

	var buffer bytes.Buffer
	buffer.WriteString("MSRP ")
	buffer.WriteString(frame.TransactionID)
	buffer.WriteByte(' ')
	if frame.Status >= 0 {
		buffer.WriteString(strconv.Itoa(frame.Status))
		buffer.WriteByte(' ')
		buffer.WriteString(frame.Reason)
	} else {
		buffer.WriteString(frame.Method)
	}
	buffer.WriteString(crlf)

	hasByteRange := false
	for _, header := range frame.Headers {
		if equalFold(header.Name, "Byte-Range") {
			hasByteRange = true
		}
		buffer.WriteString(header.Name)
		buffer.WriteString(": ")
		buffer.WriteString(header.Value)
		buffer.WriteString(crlf)
	}
	if frame.ByteRange != nil && !hasByteRange {
		buffer.WriteString("Byte-Range: ")
		buffer.WriteString(frame.ByteRange.String())
		buffer.WriteString(crlf)
	}
	buffer.WriteString(crlf)
	if len(frame.Body) > 0 {
		buffer.Write(frame.Body)
	}
	buffer.WriteString(hyphens)
	buffer.WriteString(frame.TransactionID)
	buffer.WriteByte(frame.EndFlag)
	buffer.WriteString(crlf)

	_, err := writer.Write(buffer.Bytes())
	return err
}

func validateFrame(frame *Frame) error {
	if frame == nil || !validTransactionID(frame.TransactionID) {
		return ErrInvalidTransactionID
	}
	if frame.EndFlag != '$' && frame.EndFlag != '#' && frame.EndFlag != '+' {
		return ErrInvalidEndSentinel
	}

	hasMethod := frame.Method != ""
	hasStatus := frame.Status >= 0
	if hasMethod == hasStatus {
		return ErrInvalidFrame
	}
	if hasMethod && (!validToken(frame.Method) || frame.Method != upperASCII(frame.Method)) {
		return ErrInvalidFrame
	}
	if hasStatus && (frame.Status < 100 || frame.Status > 599) {
		return ErrInvalidFrame
	}

	seen := make(map[string]bool)
	for _, header := range frame.Headers {
		if !validToken(header.Name) || header.Value == "" || !validTextString(header.Value) {
			return ErrInvalidHeader
		}
		key := upperASCII(header.Name)
		if seen[key] {
			return ErrInvalidHeader
		}
		seen[key] = true
	}

	if frame.ByteRange == nil {
		if len(frame.Body) != 0 {
			return ErrMissingByteRange
		}
		return nil
	}
	if err := validateByteRangeShape(frame.ByteRange); err != nil {
		return err
	}
	expected := frame.ByteRange.End - frame.ByteRange.Start + 1
	if frame.ByteRange.Total == 0 {
		expected = 0
	}
	if expected != len(frame.Body) {
		return ErrInvalidByteRange
	}
	return nil
}

func validateByteRangeShape(byteRange *ByteRange) error {
	if byteRange == nil {
		return ErrInvalidByteRange
	}
	if byteRange.Total < 0 || byteRange.Start < 1 || byteRange.End > byteRange.Total {
		return ErrInvalidByteRange
	}
	if byteRange.Total == 0 {
		if byteRange.Start != 1 || byteRange.End != 0 {
			return ErrInvalidByteRange
		}
		return nil
	}
	if byteRange.End < byteRange.Start {
		return ErrInvalidByteRange
	}
	return nil
}
