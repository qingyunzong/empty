package ldp

import (
	"bytes"
	"errors"
	"io"
)

// Report summarizes a successful full-stream verification.  On error, the
// returned report contains the counts decoded before the violation.
type Report struct {
	Bytes    int64
	PDUs     uint64
	Messages int
	TLVs     int
}

// VerifyStream reads an arbitrary chunked byte stream and enforces all PDU,
// message and TLV length boundaries plus the configured unknown-mandatory
// policy.  It returns the first ProtocolError and a partial Report.
func VerifyStream(reader io.Reader, options ...Option) (*Report, error) {
	decoder := NewDecoder(reader, options...)
	report := &Report{}
	for {
		message, err := decoder.Next()
		if errors.Is(err, io.EOF) {
			break
		}
		if err != nil {
			report.Bytes = decoder.StreamOffset()
			report.PDUs = decoder.PDUCount
			return report, err
		}
		report.Messages++
		report.TLVs += countTLVs(message.TLVs)
	}
	report.Bytes = decoder.StreamOffset()
	report.PDUs = decoder.PDUCount
	return report, nil
}

func countTLVs(tlvs []TLV) int {
	count := len(tlvs)
	for _, tlv := range tlvs {
		count += countTLVs(tlv.Children)
	}
	return count
}

// VerifyBytes verifies a complete in-memory LDP byte stream.
func VerifyBytes(data []byte, options ...Option) (*Report, error) {
	return VerifyStream(bytes.NewReader(data), options...)
}
