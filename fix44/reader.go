package fix44

import (
	"errors"
	"io"
)

// Reader reads FIX messages from an io.Reader using StreamDecoder. It is
// convenient for network connections and files; Feed/StreamDecoder remains the
// lower-level byte-slice API for custom transport buffers.
type Reader struct {
	source  io.Reader
	decoder *StreamDecoder
	buffer  []byte
	closed  bool
}

// NewReader wraps source with a default 4 KiB read buffer.
func NewReader(source io.Reader, opts ...Option) *Reader {
	return &Reader{
		source:  source,
		decoder: NewStreamDecoder(opts...),
		buffer:  make([]byte, 4096),
	}
}

// ReadMessage returns the next valid message. Protocol errors are returned to
// the caller after the decoder has advanced/recovered; call ReadMessage again
// to continue. At clean EOF it returns io.EOF.
func (r *Reader) ReadMessage() (*Message, error) {
	for {
		message, err := r.decoder.Next()
		if err == nil {
			return message, nil
		}
		if !errors.Is(err, ErrNeedMore) {
			return nil, err
		}

		n, readErr := r.source.Read(r.buffer)
		if n > 0 {
			if feedErr := r.decoder.Feed(r.buffer[:n]); feedErr != nil {
				return nil, feedErr
			}
		}

		if readErr != nil {
			if errors.Is(readErr, io.EOF) {
				if !r.closed {
					r.decoder.Close()
					r.closed = true
				}
				continue
			}
			return nil, readErr
		}
	}
}

// Decoder exposes the underlying incremental decoder for stats or reset.
func (r *Reader) Decoder() *StreamDecoder {
	return r.decoder
}
