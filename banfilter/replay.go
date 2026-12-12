package banfilter

import (
	"encoding/binary"
	"errors"
	"hash/crc32"
	"io"
)

// replayFunc consumes one verified frame.
type replayFunc func(frameType byte, key string, untilNanos int64)

// countingReader tracks how many bytes have been consumed so a caller can
// truncate the file back to the last fully valid frame.
type countingReader struct {
	r        io.Reader
	consumed int64
}

func (c *countingReader) read(p []byte) (int, error) {
	n, err := c.r.Read(p)
	c.consumed += int64(n)
	return n, err
}

// Read implements io.Reader so io.ReadFull can track consumed bytes.
func (c *countingReader) Read(p []byte) (int, error) { return c.read(p) }

// replayStream decodes every complete, verified frame and invokes fn for
// each. It returns the byte offset immediately after the last valid
// frame. A truncated final frame (the signature of a crash mid-write)
// yields errTornTail plus that offset, letting the caller truncate it;
// CRC or structural failures inside a fully present frame yield
// ErrCorrupt instead.
func replayStream(r io.Reader, fn replayFunc) (int64, error) {
	cr := &countingReader{r: r}
	var lenBuf [sizePrefix]byte

	for {
		offset := cr.consumed
		if _, err := io.ReadFull(cr, lenBuf[:]); err != nil {
			if errors.Is(err, io.EOF) {
				return offset, nil // clean end of log
			}
			if errors.Is(err, io.ErrUnexpectedEOF) {
				return offset, errTornTail
			}
			return offset, err
		}

		frameLen := int(binary.LittleEndian.Uint32(lenBuf[:]))
		if frameLen < headerLen+crcLen || frameLen > maxFrame {
			return offset, ErrCorrupt
		}

		frame := make([]byte, frameLen)
		if _, err := io.ReadFull(cr, frame); err != nil {
			if errors.Is(err, io.ErrUnexpectedEOF) || errors.Is(err, io.EOF) {
				return offset, errTornTail
			}
			return offset, err
		}

		body := frame[:frameLen-crcLen]
		wantCRC := binary.LittleEndian.Uint32(frame[frameLen-crcLen:])
		if crc32.Checksum(body, castagnoli) != wantCRC {
			return offset, ErrCorrupt
		}

		if body[0] != magic0 || body[1] != magic1 {
			return offset, ErrCorrupt
		}
		frameType := body[2]
		keyLen := int(binary.LittleEndian.Uint32(body[3:headerLen]))
		if keyLen > maxKeyLen {
			return offset, ErrCorrupt
		}

		var untilNanos int64
		var key string
		switch frameType {
		case frameBan:
			if len(body) != headerLen+8+keyLen {
				return offset, ErrCorrupt
			}
			untilNanos = int64(binary.LittleEndian.Uint64(body[headerLen : headerLen+8]))
			key = string(body[headerLen+8 : headerLen+8+keyLen])
		case frameUnban:
			if len(body) != headerLen+keyLen {
				return offset, ErrCorrupt
			}
			key = string(body[headerLen : headerLen+keyLen])
		default:
			return offset, ErrCorrupt
		}

		fn(frameType, key, untilNanos)
	}
}
