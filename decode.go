package ldp

import (
	"errors"
	"io"
)

// Decoder incrementally reads RFC 5036 PDUs from an arbitrary byte stream.
// It uses io.ReadFull, so reads may return any TCP chunk boundaries without
// changing the decoded message sequence.
//
// A Decoder is intended for one stream and is not safe for concurrent use.
// Independent Decoder values should be used by concurrent goroutines.
type Decoder struct {
	reader      io.Reader
	cfg         Config
	configError error
	buffer      []byte

	streamOffset int64
	pduStart     int64
	pduEnd       int
	messagePos   int

	PDUCount     uint64
	MessageCount uint64
	err          error
}

// NewDecoder creates a streaming LDP decoder.
func NewDecoder(reader io.Reader, options ...Option) *Decoder {
	cfg, err := resolveConfig(options)
	return &Decoder{
		reader:      reader,
		cfg:         cfg,
		configError: err,
	}
}

// Next returns the next LDP message.  It returns io.EOF cleanly at a PDU
// boundary.  Any framing or policy error is terminal: later Next calls return
// the same error because a length-delimited stream cannot be safely advanced
// after a violated boundary.
func (d *Decoder) Next() (*Message, error) {
	if d.err != nil {
		return nil, d.err
	}
	if d.configError != nil {
		d.err = d.configError
		return nil, d.err
	}

	for d.messagePos >= d.pduEnd {
		if err := d.readPDU(); err != nil {
			d.err = err
			return nil, err
		}
	}

	message, next, err := parseMessageAt(d.buffer, d.messagePos, d.pduEnd, d.cfg, int(d.pduStart))
	if err != nil {
		d.err = err
		return nil, err
	}
	d.messagePos = next
	d.MessageCount++
	return message, nil
}

// StreamOffset returns the number of stream bytes consumed by complete PDU
// frames currently loaded or processed.
func (d *Decoder) StreamOffset() int64 { return d.streamOffset }

func (d *Decoder) readPDU() error {
	var prefix [pduPrefixSize]byte
	pduStart := d.streamOffset
	n, err := io.ReadFull(d.reader, prefix[:])
	if err != nil {
		if errors.Is(err, io.EOF) && n == 0 {
			return io.EOF
		}
		return &ProtocolError{
			Kind:     ErrTruncated,
			Cause:    err,
			Stage:    "pdu header",
			Offset:   int(pduStart),
			Expected: pduPrefixSize,
			Actual:   n,
			Detail:   "short PDU prefix",
		}
	}

	version := uint16(prefix[0])<<8 | uint16(prefix[1])
	pduLength := int(uint16(prefix[2])<<8 | uint16(prefix[3]))
	if version != Version1 {
		return protocolError(ErrBadVersion, "pdu header", int(pduStart),
			"RFC 5036 version must be 1")
	}
	if pduLength < pduLengthMinimum {
		return lengthError(ErrBadPDULength, "pdu length", int(pduStart)+versionSize,
			pduLengthMinimum, pduLength)
	}
	frameSize := pduPrefixSize + pduLength
	if frameSize > d.cfg.MaxPDUFrame {
		return lengthError(ErrBadPDULength, "pdu length", int(pduStart)+versionSize,
			d.cfg.MaxPDUFrame-pduPrefixSize, pduLength)
	}

	// A fresh frame buffer gives every returned Message/ TLV stable backing
	// storage until the caller releases it.  The buffer is at most the RFC
	// 16-bit PDU limit plus four prefix bytes.
	raw := make([]byte, frameSize)
	copy(raw[:pduPrefixSize], prefix[:])
	if _, err := io.ReadFull(d.reader, raw[pduPrefixSize:]); err != nil {
		return &ProtocolError{
			Kind:     ErrTruncated,
			Cause:    err,
			Stage:    "pdu body",
			Offset:   int(pduStart) + pduPrefixSize,
			Expected: pduLength,
			Actual:   0,
			Detail:   "short PDU body",
		}
	}

	if err := validateMessageFrames(raw, pduFixedHeaderSize, frameSize, int(pduStart)); err != nil {
		return err
	}

	d.buffer = raw
	d.pduStart = pduStart
	d.streamOffset += int64(frameSize)
	d.pduEnd = frameSize
	d.messagePos = pduFixedHeaderSize
	d.PDUCount++
	return nil
}

// Scan decodes an entire stream and calls visit for every message.  It stops
// on the first protocol error or when visit returns an error.  Unlike
// DecodeAll, it does not retain the message slice.
func Scan(reader io.Reader, visit func(*Message) error, options ...Option) error {
	decoder := NewDecoder(reader, options...)
	for {
		message, err := decoder.Next()
		if errors.Is(err, io.EOF) {
			return nil
		}
		if err != nil {
			return err
		}
		if err := visit(message); err != nil {
			return err
		}
	}
}

// DecodeAll reads every message from reader into a slice.  This convenience
// API retains all messages and is appropriate for bounded offline inputs;
// use Scan or Decoder.Next for an unbounded live stream.
func DecodeAll(reader io.Reader, options ...Option) ([]*Message, error) {
	messages := make([]*Message, 0)
	err := Scan(reader, func(message *Message) error {
		messages = append(messages, message)
		return nil
	}, options...)
	return messages, err
}

// DecodePDUs reads every complete PDU from reader.  It is the streaming-reader
// equivalent of ParsePDUs.
func DecodePDUs(reader io.Reader, options ...Option) ([]*PDU, error) {
	cfg, err := resolveConfig(options)
	if err != nil {
		return nil, err
	}
	pdus := make([]*PDU, 0)
	for {
		pdu, readErr := ReadPDU(reader, func(c *Config) { *c = cfg })
		if errors.Is(readErr, io.EOF) {
			return pdus, nil
		}
		if readErr != nil {
			return pdus, readErr
		}
		pdus = append(pdus, pdu)
	}
}
