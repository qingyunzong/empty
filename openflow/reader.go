package openflow

import (
	"encoding/binary"
	"io"
)

// Next returns the next complete, validated frame. Multipart continuation
// fragments are consumed internally and only the terminating (OFPMPF_MORE
// clear) fragment yields a reassembled frame.
//
// It returns io.EOF at a clean stream end, ErrTruncated when EOF lands inside a
// frame or an open multipart exchange, and any other error as a fatal framing
// failure. Per-frame protocol anomalies are delivered on Frame.Err instead.
func (r *Reader) Next() (*Frame, error) {
	for {
		if len(r.buf) < HeaderLen {
			if err := r.fill(HeaderLen); err != nil {
				return nil, r.ioErr(err)
			}
		}

		// The length field is authoritative for framing; it is bounds-checked
		// before any body access so malformed lengths can never read past the
		// buffer.
		frameLen := int(binary.BigEndian.Uint16(r.buf[2:4]))
		if frameLen < HeaderLen {
			return nil, ErrBadLength
		}
		if len(r.buf) < frameLen {
			if err := r.fill(frameLen); err != nil {
				return nil, r.ioErr(err)
			}
		}

		raw := r.take(frameLen)
		f := r.buildFrame(raw)
		if !r.lenientVersion && raw[0] != Version13 {
			return nil, ErrBadVersion
		}

		if f.Type != OFPTMultipartRequest && f.Type != OFPTMultipartReply {
			if r.mpOpen {
				// A non-multipart frame while a transaction is open means the
				// terminating fragment was lost: discard the leaked state and
				// flag the anomaly on the offending frame.
				r.attachAndDrop(f, ErrMPReorder)
			} else {
				r.validateFrame(f)
			}
			return f, nil
		}

		done, err := r.ingestMultipart(f)
		if err != nil {
			return nil, err
		}
		if done {
			return f, nil
		}
		// Continuation fragment; raw buffer is owned by r.mpBody now (or was
		// discarded). Loop for the next frame.
	}
}

// fill guarantees at least need bytes in r.buf, growing/compacting the buffer
// and reading from the source until satisfied or the source fails.
func (r *Reader) fill(need int) error {
	if len(r.buf) >= need {
		return nil
	}
	if cap(r.buf) < need {
		size := cap(r.buf) * 2
		if size < need {
			size = need
		}
		if size > readBufferMax {
			// Cap the retained buffer at one max-size frame; frameLen itself
			// is uint16 so need never exceeds 65535.
			size = readBufferMax
		}
		grown := make([]byte, len(r.buf), size)
		copy(grown, r.buf)
		r.buf = grown
	}
	for len(r.buf) < need {
		n, err := r.src.Read(r.buf[len(r.buf):cap(r.buf)])
		if n > 0 {
			r.buf = r.buf[:len(r.buf)+n]
		}
		if err != nil {
			if err == io.EOF && len(r.buf) > 0 {
				return io.ErrUnexpectedEOF
			}
			return err
		}
	}
	return nil
}

// take removes the first n bytes and returns them in a freshly owned slice, so
// the returned frame never aliases the internal read buffer.
func (r *Reader) take(n int) []byte {
	out := make([]byte, n)
	copy(out, r.buf[:n])
	remaining := copy(r.buf, r.buf[n:])
	r.buf = r.buf[:remaining]
	return out
}

func (r *Reader) ioErr(err error) error {
	if err == io.ErrUnexpectedEOF {
		if r.mpOpen {
			r.dropMP()
		}
		return ErrTruncated
	}
	if err == io.EOF {
		if r.mpOpen {
			r.dropMP()
			return ErrTruncated
		}
		return io.EOF
	}
	return err
}

func (r *Reader) buildFrame(raw []byte) *Frame {
	return &Frame{
		Type: raw[1],
		XID:  binary.BigEndian.Uint32(raw[4:8]),
		Raw:  raw,
		Body: raw[HeaderLen:],
	}
}

func (r *Reader) attachAndDrop(f *Frame, err error) {
	if f.Err == nil {
		f.Err = err
	}
	r.dropMP()
	r.validateFrame(f)
}

// ingestMultipart applies the multipart state machine. It returns done=true
// when f (reassembled in place) must be delivered to the caller.
func (r *Reader) ingestMultipart(f *Frame) (bool, error) {
	body := f.Body
	if len(body) < multipartHeaderLen-HeaderLen {
		f.Err = ErrMPBody
		if r.mpOpen {
			r.dropMP()
		}
		return true, nil
	}
	flags := binary.BigEndian.Uint16(body[2:4])
	if flags&^OFPMPFMore != 0 {
		f.Err = ErrMPFlags
		r.dropMP()
		return true, nil
	}
	selector := binary.BigEndian.Uint16(body[0:2])
	fragBody := body[multipartHeaderLen-HeaderLen:]
	more := flags&OFPMPFMore != 0

	if !r.mpOpen {
		if !more {
			// Single-part multipart message: validate in place and deliver.
			f.MP = &Multipart{MPType: selector, Flags: flags, Fragments: 1}
			r.validateFrame(f)
			return true, nil
		}
		if err := r.startMP(f, selector, fragBody); err != nil {
			f.Err = err
			r.dropMP()
			return true, nil
		}
		return false, nil
	}

	// Continuation must belong to exactly the open transaction.
	if f.Type != r.mpType || f.XID != r.mpXID || selector != r.mpSelector {
		r.attachAndDrop(f, ErrMPReorder)
		return true, nil
	}
	if !more {
		return r.finishMP(f, flags, selector, fragBody)
	}

	if err := r.appendMP(fragBody); err != nil {
		f.Err = err
		return true, nil
	}
	return false, nil
}

func (r *Reader) startMP(f *Frame, selector uint16, fragBody []byte) error {
	if len(fragBody) > r.maxMPBytes {
		return ErrMPOverflow
	}
	r.mpOpen = true
	r.mpType = f.Type
	r.mpXID = f.XID
	r.mpSelector = selector
	r.mpFragments = 1
	r.mpErr = f.Err
	r.mpBody = mpPool.Get(len(fragBody))
	copy(r.mpBody, fragBody)
	return nil
}

func (r *Reader) appendMP(fragBody []byte) error {
	r.mpFragments++
	total := len(r.mpBody) + len(fragBody)
	if total < len(r.mpBody) || r.mpFragments > r.maxFragments || total > r.maxMPBytes {
		r.dropMP()
		return ErrMPOverflow
	}
	merged := make([]byte, len(r.mpBody)+len(fragBody))
	copy(merged, r.mpBody)
	copy(merged[len(r.mpBody):], fragBody)
	if cap(r.mpBody) > HeaderLen {
		mpPool.Put(r.mpBody[:cap(r.mpBody)])
	}
	r.mpBody = merged
	return nil
}

func (r *Reader) finishMP(f *Frame, flags, selector uint16, lastBody []byte) (bool, error) {
	if err := r.appendMP(lastBody); err != nil {
		f.Err = err
		return true, nil
	}
	total := len(r.mpBody)
	raw := make([]byte, multipartHeaderLen+total)
	raw[0] = Version13
	raw[1] = f.Type
	// A reassembled body may exceed the 16-bit length field; encode 0 then and
	// document MP/Body as authoritative. Wire-sized exchanges keep the value.
	if multipartHeaderLen+total <= MaxFrameLen-1 {
		binary.BigEndian.PutUint16(raw[2:4], uint16(multipartHeaderLen+total))
	}
	binary.BigEndian.PutUint32(raw[4:8], f.XID)
	binary.BigEndian.PutUint16(raw[8:10], selector)
	// flags stay zero: this is the assembled terminating message.
	copy(raw[multipartHeaderLen:], r.mpBody)

	frags := r.mpFragments
	firstErr := r.mpErr
	r.dropMP()

	f.Raw = raw
	f.Body = raw[HeaderLen:]
	f.MP = &Multipart{MPType: selector, Flags: flags, Fragments: frags}
	if f.Err == nil {
		f.Err = firstErr
	}
	r.validateFrame(f)
	return true, nil
}
