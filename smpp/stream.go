package smpp

import (
	"io"
	"sync"
)

// Decoder reads SMPP frames from a streaming reader, typically a net.Conn.
//
// A Decoder is intended for one connection and one goroutine. The underlying
// reader may return arbitrary byte chunks, including one octet at a time;
// io.ReadFull reassembles the fixed header and the bounded frame body.
type Decoder struct {
	r io.Reader
}

// NewDecoder creates a streaming frame decoder.
func NewDecoder(r io.Reader) *Decoder {
	return &Decoder{r: r}
}

// ReadFrame reads and validates the header, allocates exactly the declared
// frame size (never more than MaxFrameSize), and returns the complete raw
// frame together with its validated header.
func (d *Decoder) ReadFrame() ([]byte, Header, error) {
	var headerBytes [HeaderSize]byte
	if _, err := io.ReadFull(d.r, headerBytes[:]); err != nil {
		return nil, Header{}, err
	}
	header, err := ParseHeader(headerBytes[:])
	if err != nil {
		return nil, Header{}, err
	}

	frame := make([]byte, int(header.CommandLength))
	copy(frame[:HeaderSize], headerBytes[:])
	if _, err := io.ReadFull(d.r, frame[HeaderSize:]); err != nil {
		return nil, header, err
	}
	return frame, header, nil
}

// ReadPDU reads one frame and applies the strict SMPP structural decoder.
// io.EOF is returned cleanly when the connection ends before a new header;
// io.ErrUnexpectedEOF is returned for a truncated header or body.
func (d *Decoder) ReadPDU() (*PDU, error) {
	frame, _, err := d.ReadFrame()
	if err != nil {
		return nil, err
	}
	return DecodePDU(frame)
}

// IncrementalDecoder reassembles frames from arbitrary Push chunks. It copies
// every emitted frame, so returned PDUs do not alias the internal accumulator
// or caller chunk buffers. The retained incomplete prefix is always shorter
// than the next validated frame and therefore bounded by MaxFrameSize.
type IncrementalDecoder struct {
	buf []byte
}

// NewIncrementalDecoder creates a chunk-oriented decoder.
func NewIncrementalDecoder() *IncrementalDecoder {
	return &IncrementalDecoder{}
}

// Push feeds one TCP read chunk and returns all complete, valid PDUs currently
// available. Partial data is retained until later chunks complete a frame.
func (d *IncrementalDecoder) Push(chunk []byte) ([]*PDU, error) {
	if len(chunk) == 0 {
		return nil, nil
	}
	pdus := make([]*PDU, 0)
	emitted := false
	d.buf = append(d.buf, chunk...)

	for len(d.buf) >= HeaderSize {
		header, err := ParseHeader(d.buf)
		if err != nil {
			d.Reset()
			return pdus, err
		}
		frameLength := int(header.CommandLength)
		if len(d.buf) < frameLength {
			break
		}

		frame := make([]byte, frameLength)
		copy(frame, d.buf[:frameLength])
		pdu, err := DecodePDU(frame)
		if err != nil {
			d.Reset()
			return pdus, err
		}
		pdus = append(pdus, pdu)
		emitted = true
		d.buf = d.buf[frameLength:]
	}

	if emitted {
		if len(d.buf) > 0 {
			remainder := make([]byte, len(d.buf))
			copy(remainder, d.buf)
			d.buf = remainder
		} else {
			d.buf = nil
		}
	}
	return pdus, nil
}

// Buffered returns the number of incomplete octets retained internally.
func (d *IncrementalDecoder) Buffered() int {
	return len(d.buf)
}

// Reset discards any retained partial frame.
func (d *IncrementalDecoder) Reset() {
	d.buf = nil
}

// Writer serializes PDUs to an underlying io.Writer. A mutex makes WritePDU
// safe for concurrent goroutines sharing one connection writer and prevents
// two frames from being interleaved.
type Writer struct {
	w  io.Writer
	mu sync.Mutex
}

// NewWriter wraps a connection or other byte writer.
func NewWriter(w io.Writer) *Writer {
	return &Writer{w: w}
}

// WritePDU encodes and atomically writes one complete PDU.
func (w *Writer) WritePDU(pdu *PDU) error {
	if w == nil || w.w == nil {
		return ErrInvalidWriter
	}
	frame, err := EncodePDU(pdu)
	if err != nil {
		return err
	}

	w.mu.Lock()
	defer w.mu.Unlock()
	for len(frame) > 0 {
		n, err := w.w.Write(frame)
		if err != nil {
			return err
		}
		if n <= 0 {
			return io.ErrShortWrite
		}
		if n > len(frame) {
			return io.ErrShortWrite
		}
		frame = frame[n:]
	}
	return nil
}
