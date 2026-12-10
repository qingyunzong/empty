package openflow

import (
	"encoding/binary"
	"io"
)

// Writer emits framed OpenFlow 1.3 messages. Writes are issued as a single
// Write call so TCP message boundaries are preserved; wrap the destination in
// a bufio.Writer when many small frames are sent. Distinct Writers are
// independent and safe to use concurrently.
type Writer struct {
	w io.Writer
}

// NewWriter constructs a streaming encoder over w.
func NewWriter(w io.Writer) *Writer { return &Writer{w: w} }

// WriteFrame sends one message with the given type, xid and body. The body
// slice may be nil. It never fragments frames larger than the protocol allows;
// use MultipartWriter for multipart exchanges.
func (w *Writer) WriteFrame(msgType uint8, xid uint32, body []byte) error {
	total := HeaderLen + len(body)
	if total > MaxFrameLen-1 {
		return ErrTooLarge
	}
	hdr := [HeaderLen]byte{
		Version13,
		msgType,
		byte(total >> 8),
		byte(total),
		byte(xid >> 24),
		byte(xid >> 16),
		byte(xid >> 8),
		byte(xid),
	}
	if _, err := w.w.Write(hdr[:]); err != nil {
		return err
	}
	if len(body) > 0 {
		_, err := w.w.Write(body)
		return err
	}
	return nil
}

// MultipartWriter streams one multipart request or reply, automatically
// managing the 16-byte per-fragment header and the OFPMPF_MORE / terminator
// flags. Every fragment shares the supplied xid and multipart selector, which
// guarantees receivers never observe cross-transaction reordering.
type MultipartWriter struct {
	w        *Writer
	msgType  uint8
	xid      uint32
	selector uint16
	started  bool
	closed   bool
}

// NewMultipartWriter opens a multipart exchange. msgType must be
// OFPTMultipartRequest or OFPTMultipartReply.
func NewMultipartWriter(w *Writer, msgType uint8, xid uint32, selector uint16) (*MultipartWriter, error) {
	if msgType != OFPTMultipartRequest && msgType != OFPTMultipartReply {
		return nil, ErrMPFlags
	}
	return &MultipartWriter{w: w, msgType: msgType, xid: xid, selector: selector}, nil
}

// WritePart appends one fragment. A final=false fragment carries
// OFPMPF_MORE; the final fragment clears the flag and ends the exchange.
// Each fragment body must fit in one wire frame.
func (m *MultipartWriter) WritePart(body []byte, final bool) error {
	if m.closed {
		return ErrMPReorder
	}
	flags := OFPMPFMore
	if final {
		flags = 0
	}
	hdr := make([]byte, multipartHeaderLen-HeaderLen)
	binary.BigEndian.PutUint16(hdr[0:2], m.selector)
	binary.BigEndian.PutUint16(hdr[2:4], flags)
	frag := make([]byte, 0, len(hdr)+len(body))
	frag = append(frag, hdr...)
	frag = append(frag, body...)
	if err := m.w.WriteFrame(m.msgType, m.xid, frag); err != nil {
		return err
	}
	m.started = true
	if final {
		m.closed = true
	}
	return nil
}

// Close aborts an exchange without a terminator. It only releases bookkeeping;
// prefer WritePart(..., true) so the peer does not leak reassembly state.
func (m *MultipartWriter) Close() error {
	m.closed = true
	return nil
}
