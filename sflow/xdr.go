package sflow

// Package sflow implements an sFlow version 5 (sFlow.org / RFC 3176
// lineage) datagram codec over XDR (RFC 4506): big-endian, 4-byte
// aligned. It also provides datagram sequence-loss detection and
// sampling-rate based traffic rate estimation.
//
// Only the Go standard library is used.

import (
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"net"
)

// Sentinel errors. Callers can use errors.Is to classify failures.
var (
	// ErrTruncated is returned when a declared structure runs past the
	// end of its enclosing container or the UDP payload.
	ErrTruncated = errors.New("sflow: truncated datagram")
	// ErrMalformed is returned for structurally invalid but fully
	// contained data, e.g. bad version, bad alignment or unknown
	// address families.
	ErrMalformed = errors.New("sflow: malformed datagram")
)

func malformed(format string, args ...any) error {
	return fmt.Errorf("%w: %s", ErrMalformed, fmt.Sprintf(format, args...))
}

func truncated() error {
	return fmt.Errorf("%w: %s", ErrTruncated, io.ErrUnexpectedEOF.Error())
}

// xdrReader is a bounds-checked big-endian XDR cursor over a fixed
// buffer. Every read is validated against the remaining capacity of
// the (possibly nested) container, so a malformed length field can
// never cause an out-of-bounds read.
type xdrReader struct {
	buf []byte
	off int
}

func (r *xdrReader) remaining() int { return len(r.buf) - r.off }

func (r *xdrReader) u32() (uint32, error) {
	if r.remaining() < 4 {
		return 0, truncated()
	}
	v := binary.BigEndian.Uint32(r.buf[r.off:])
	r.off += 4
	return v, nil
}

func (r *xdrReader) u64() (uint64, error) {
	if r.remaining() < 8 {
		return 0, truncated()
	}
	v := binary.BigEndian.Uint64(r.buf[r.off:])
	r.off += 8
	return v, nil
}

// bytes returns a copy of the next n bytes.
func (r *xdrReader) bytes(n int) ([]byte, error) {
	if n < 0 || n > r.remaining() {
		return nil, truncated()
	}
	out := make([]byte, n)
	copy(out, r.buf[r.off:r.off+n])
	r.off += n
	return out, nil
}

// sub returns a child reader bounded to exactly n bytes. Nested
// containers therefore can never read beyond their declared length or
// the outer UDP payload.
func (r *xdrReader) sub(n int) (*xdrReader, error) {
	b, err := r.bytes(n)
	if err != nil {
		return nil, err
	}
	return &xdrReader{buf: b}, nil
}

// opaque reads an XDR variable-length opaque: a uint32 length followed
// by that many bytes and zero padding to the next 4-byte boundary. A
// truncated padding tail is rejected.
func (r *xdrReader) opaque() ([]byte, error) {
	n, err := r.u32()
	if err != nil {
		return nil, err
	}
	length := int(n)
	pad := (4 - length%4) % 4
	if length < 0 || length+pad > r.remaining() {
		return nil, truncated()
	}
	data := make([]byte, length)
	copy(data, r.buf[r.off:r.off+length])
	r.off += length + pad
	return data, nil
}

// address reads an sFlow union address: address_type discriminator
// followed by a 4-byte IPv4 or 16-byte IPv6 address.
func (r *xdrReader) address() (net.IP, error) {
	typ, err := r.u32()
	if err != nil {
		return nil, err
	}
	switch typ {
	case AddressTypeIPv4:
		b, err := r.bytes(4)
		if err != nil {
			return nil, err
		}
		return net.IP(b).To4(), nil
	case AddressTypeIPv6:
		b, err := r.bytes(16)
		if err != nil {
			return nil, err
		}
		return net.IP(b), nil
	default:
		return nil, malformed("unknown agent address type %d", typ)
	}
}

// xdrWriter builds canonical big-endian XDR.
type xdrWriter struct {
	buf []byte
}

func (w *xdrWriter) u32(v uint32) {
	w.buf = binary.BigEndian.AppendUint32(w.buf, v)
}

func (w *xdrWriter) u64(v uint64) {
	w.buf = binary.BigEndian.AppendUint64(w.buf, v)
}

func (w *xdrWriter) raw(b []byte) {
	w.buf = append(w.buf, b...)
}

// opaque writes a length-prefixed opaque with 4-byte alignment padding.
func (w *xdrWriter) opaque(b []byte) {
	w.u32(uint32(len(b)))
	w.buf = append(w.buf, b...)
	for i := (4 - len(b)%4) % 4; i > 0; i-- {
		w.buf = append(w.buf, 0)
	}
}

func (w *xdrWriter) address(ip net.IP) error {
	if v4 := ip.To4(); v4 != nil {
		w.u32(AddressTypeIPv4)
		w.buf = append(w.buf, v4.To4()...)
		return nil
	}
	if len(ip) == net.IPv6len {
		w.u32(AddressTypeIPv6)
		w.buf = append(w.buf, ip...)
		return nil
	}
	return malformed("invalid IP address %q", ip.String())
}
