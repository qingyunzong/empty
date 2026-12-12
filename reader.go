package rdb

import (
	"errors"
	"io"
)

const maxConsecutiveEmptyReads = 100

// streamReader is a small bounded buffered reader. Unlike bufio.Reader it
// updates the RDB checksum only when bytes are logically consumed, not when
// they are prefetched, and it can report how many bytes remain when the source
// supports that operation.
type streamReader struct {
	src  io.Reader
	buf  []byte
	head int
	tail int

	pos     int64
	rawRead int64
	readErr error
	empty   int
	hashing bool
	crc     uint64
	haveLen bool
}

func newStreamReader(src io.Reader, size int) *streamReader {
	r := &streamReader{
		src:     src,
		buf:     make([]byte, size),
		hashing: true,
	}
	if _, ok := src.(interface{ Len() int }); ok {
		r.haveLen = true
	}
	return r
}

func (r *streamReader) buffered() int { return r.tail - r.head }

func (r *streamReader) fill() error {
	if r.buffered() > 0 {
		return nil
	}
	if r.readErr != nil {
		return r.readErr
	}
	r.head, r.tail = 0, 0
	for {
		n, err := r.src.Read(r.buf)
		if n < 0 || n > len(r.buf) {
			return errors.New("rdb: reader returned an invalid count")
		}
		if n > 0 {
			r.rawRead += int64(n)
			r.tail = n
			r.empty = 0
			if err != nil {
				r.readErr = err
			} else {
				r.readErr = nil
			}
			return nil
		}
		if err != nil {
			r.readErr = err
			return err
		}
		r.empty++
		if r.empty >= maxConsecutiveEmptyReads {
			r.readErr = io.ErrNoProgress
			return r.readErr
		}
	}
}

func (r *streamReader) readByte() (byte, error) {
	if r.buffered() == 0 {
		if err := r.fill(); err != nil {
			return 0, err
		}
	}
	b := r.buf[r.head]
	r.head++
	r.pos++
	if r.hashing {
		r.crc = crc64Tables[0][byte(r.crc)^b] ^ (r.crc >> 8)
	}
	return b, nil
}

func (r *streamReader) peekByte() (byte, error) {
	if r.buffered() == 0 {
		if err := r.fill(); err != nil {
			return 0, err
		}
	}
	return r.buf[r.head], nil
}

func (r *streamReader) readFull(dst []byte) error {
	return r.readFullMode(dst, r.hashing)
}

func (r *streamReader) readFullNoHash(dst []byte) error {
	return r.readFullMode(dst, false)
}

func (r *streamReader) readFullMode(dst []byte, hash bool) error {
	written := 0
	for written < len(dst) {
		if r.buffered() == 0 {
			if err := r.fill(); err != nil {
				if errors.Is(err, io.EOF) {
					return ErrTruncated
				}
				return err
			}
		}
		n := copy(dst[written:], r.buf[r.head:r.tail])
		if hash {
			r.crc = crc64Update(r.crc, dst[written:written+n])
		}
		r.head += n
		r.pos += int64(n)
		written += n
	}
	return nil
}

func (r *streamReader) skip(n uint64) error {
	for n > 0 {
		if r.buffered() == 0 {
			if err := r.fill(); err != nil {
				if errors.Is(err, io.EOF) {
					return ErrTruncated
				}
				return err
			}
		}
		avail := uint64(r.buffered())
		if avail > n {
			avail = n
		}
		if r.hashing {
			r.crc = crc64Update(r.crc, r.buf[r.head:r.head+int(avail)])
		}
		r.head += int(avail)
		r.pos += int64(avail)
		n -= avail
	}
	return nil
}

// remaining returns the exact number of unconsumed bytes when the source can
// report it. It is used to reject impossible lengths before allocating.
func (r *streamReader) remaining() (int64, bool) {
	if r.haveLen {
		if lr, ok := r.src.(interface{ Len() int }); ok {
			return int64(lr.Len()) + int64(r.buffered()), true
		}
	}
	return 0, false
}
