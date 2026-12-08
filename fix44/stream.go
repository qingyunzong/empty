package fix44

import (
	"bytes"
	"errors"
	"io"
	"sync"
)

// Stats contains counters for a StreamDecoder.
type Stats struct {
	// Messages is the number of successfully decoded messages.
	Messages uint64
	// Bytes is the number of bytes accepted by Write/Feed.
	Bytes uint64
	// ProtocolErrors is the number of rejected candidates returned by Next.
	ProtocolErrors uint64
	// Resyncs is the number of times garbage or a rejected frame was skipped.
	Resyncs uint64
}

// StreamDecoder reassembles FIX frames from arbitrarily segmented byte input.
//
// A StreamDecoder is safe for concurrent use. A typical single-producer
// pipeline calls Feed from the network read loop and Next from the processing
// loop; the mutex also permits concurrent Feed/Next callers.
type StreamDecoder struct {
	mu     sync.Mutex
	cfg    config
	buf    []byte
	closed bool
	stats  Stats
}

// Compile-time interface checks.
var (
	_ io.Writer = (*StreamDecoder)(nil)
	_ io.Closer = (*StreamDecoder)(nil)
)

type candidate struct {
	start int
	end   int
}

// NewStreamDecoder creates an incremental reassembler with strict defaults.
func NewStreamDecoder(opts ...Option) *StreamDecoder {
	cfg := defaultConfig()
	for _, option := range opts {
		option(&cfg)
	}
	return &StreamDecoder{cfg: cfg}
}

// Write appends p to the reassembly buffer and implements io.Writer. It always
// reports len(p) bytes accepted unless the decoder has been closed.
func (d *StreamDecoder) Write(p []byte) (int, error) {
	if len(p) == 0 {
		return 0, nil
	}
	d.mu.Lock()
	defer d.mu.Unlock()
	if d.closed {
		return 0, ErrClosed
	}
	d.buf = append(d.buf, p...)
	d.stats.Bytes += uint64(len(p))
	return len(p), nil
}

// Feed appends a byte segment. It is a convenience alias for Write.
func (d *StreamDecoder) Feed(p []byte) error {
	_, err := d.Write(p)
	return err
}

// Close marks the input as complete. After Close, Next attempts to validate the
// final buffered tail instead of waiting for more bytes, and eventually
// returns io.EOF once the buffer is empty.
func (d *StreamDecoder) Close() error {
	d.mu.Lock()
	defer d.mu.Unlock()
	d.closed = true
	return nil
}

// Reset discards buffered bytes and counters and clears the closed state.
// It is safe to call concurrently with other methods.
func (d *StreamDecoder) Reset() {
	d.mu.Lock()
	defer d.mu.Unlock()
	d.buf = nil
	d.closed = false
	d.stats = Stats{}
}

// Buffered returns the number of bytes currently retained.
func (d *StreamDecoder) Buffered() int {
	d.mu.Lock()
	defer d.mu.Unlock()
	return len(d.buf)
}

// Stats returns a snapshot of decoder counters.
func (d *StreamDecoder) Stats() Stats {
	d.mu.Lock()
	defer d.mu.Unlock()
	return d.stats
}

// consumeLocked advances the unconsumed buffer. Consuming the whole buffer
// resets length while retaining the backing array and its capacity for the
// common one-frame-per-Feed hot path.
func (d *StreamDecoder) consumeLocked(n int) {
	if n <= 0 {
		return
	}
	if n >= len(d.buf) {
		d.buf = d.buf[:0]
		return
	}
	d.buf = d.buf[n:]
}

// Next returns the next valid message.
//
// It returns ErrNeedMore when another byte segment is required. A rejected but
// complete candidate is returned as a *ProtocolError; with recovery enabled
// (the default), the decoder advances past that candidate or resynchronizes
// at the next BeginPrefix before returning. Call Next again to continue.
// After Close and complete drainage, Next returns io.EOF.
func (d *StreamDecoder) Next() (*Message, error) {
	d.mu.Lock()
	defer d.mu.Unlock()

	for {
		if len(d.buf) == 0 {
			if d.closed {
				return nil, io.EOF
			}
			return nil, ErrNeedMore
		}

		cand, err := d.locateLocked()
		if err != nil {
			if errors.Is(err, ErrNeedMore) {
				if !d.closed {
					return nil, ErrNeedMore
				}
				return d.finishTailLocked()
			}
			return nil, err
		}

		frame := d.buf[cand.start:cand.end]
		message, decodeErr := decodeFrame(frame, &d.cfg)
		if decodeErr == nil {
			d.consumeLocked(cand.end)
			d.stats.Messages++
			if cand.start > 0 {
				d.stats.Resyncs++
			}
			return message, nil
		}

		d.stats.ProtocolErrors++
		if !d.cfg.recover {
			return nil, decodeErr
		}

		advance := d.recoveryAdvanceLocked(cand, decodeErr)
		if advance <= cand.start || advance > len(d.buf) {
			advance = cand.end
		}
		if advance <= 0 {
			advance = cand.end
		}
		d.consumeLocked(advance)
		d.stats.Resyncs++
		return nil, decodeErr
	}
}

func (d *StreamDecoder) finishTailLocked() (*Message, error) {
	message, err := decodeFrame(d.buf, &d.cfg)
	d.buf = nil
	if err != nil {
		d.stats.ProtocolErrors++
		return nil, err
	}
	d.stats.Messages++
	return message, nil
}

func (d *StreamDecoder) locateLocked() (candidate, error) {
	buffer := d.buf
	beginPrefix := []byte(BeginPrefix)
	checksumMarker := []byte("9=")

	if bytes.HasPrefix(buffer, beginPrefix) {
		return locateCandidate(buffer, 0, true, d.cfg, d.closed)
	}
	if bytes.HasPrefix(buffer, []byte("8=")) {
		return locateCandidate(buffer, 0, true, d.cfg, d.closed)
	}
	if !d.cfg.requireBeginString && bytes.HasPrefix(buffer, checksumMarker) {
		return locateCandidate(buffer, 0, false, d.cfg, d.closed)
	}
	if index := bytes.Index(buffer, beginPrefix); index >= 0 {
		return locateCandidate(buffer, index, true, d.cfg, d.closed)
	}
	if index := bytes.Index(buffer, []byte("8=")); index >= 0 {
		return locateCandidate(buffer, index, true, d.cfg, d.closed)
	}
	if !d.cfg.requireBeginString {
		searchFrom := 0
		for searchFrom < len(buffer) {
			relative := bytes.Index(buffer[searchFrom:], checksumMarker)
			if relative < 0 {
				break
			}
			index := searchFrom + relative
			cand, err := locateCandidate(buffer, index, false, d.cfg, d.closed)
			if err == nil {
				return cand, nil
			}
			if errors.Is(err, ErrNeedMore) {
				return candidate{}, ErrNeedMore
			}
			searchFrom = index + len(checksumMarker)
		}
	}
	return candidate{}, ErrNeedMore
}

func locateCandidate(buffer []byte, start int, hasBegin bool, cfg config, closed bool) (candidate, error) {
	position := start
	if hasBegin {
		if bytes.HasPrefix(buffer[start:], []byte(BeginPrefix)) {
			position = start + len(BeginPrefix)
		} else {
			if start+2 > len(buffer) || buffer[start] != '8' || buffer[start+1] != '=' {
				return candidate{}, protocolError(CodeMissingBeginString, start, 8, "invalid begin candidate")
			}
			valueStart := start + 2
			sohRelative := bytes.IndexByte(buffer[valueStart:], SOH)
			if sohRelative < 0 {
				if closed {
					return candidate{start: start, end: len(buffer)}, nil
				}
				return candidate{}, ErrNeedMore
			}
			position = valueStart + sohRelative + 1
		}
	} else if !bytes.HasPrefix(buffer[start:], []byte("9=")) {
		return candidate{}, protocolError(CodeMissingBodyLength, start, 9, "invalid tag 9 candidate")
	}

	if position+2 > len(buffer) || buffer[position] != '9' || buffer[position+1] != '=' {
		if closed {
			return candidate{start: start, end: len(buffer)}, nil
		}
		return candidate{}, ErrNeedMore
	}

	digitsStart := position + 2
	sohRelative := bytes.IndexByte(buffer[digitsStart:], SOH)
	if sohRelative < 0 {
		if closed {
			return candidate{start: start, end: len(buffer)}, nil
		}
		return candidate{}, ErrNeedMore
	}

	digitsEnd := digitsStart + sohRelative
	bodyLength, parseErr := parseDecimal(buffer[digitsStart:digitsEnd])
	if parseErr != nil || bodyLength > cfg.maxBodyLength {
		// Let Decode emit the precise invalid-length/too-large error. The
		// candidate ends after the complete tag 9 field.
		return candidate{start: start, end: digitsEnd + 1}, nil
	}

	bodyStart := digitsEnd + 1
	checksumStart := bodyStart + bodyLength
	if checksumStart < bodyStart || checksumStart > len(buffer) ||
		len(buffer)-checksumStart < checksumFieldLen {
		if closed {
			return candidate{start: start, end: len(buffer)}, nil
		}
		return candidate{}, ErrNeedMore
	}

	return candidate{
		start: start,
		end:   checksumStart + checksumFieldLen,
	}, nil
}

func (d *StreamDecoder) recoveryAdvanceLocked(cand candidate, decodeErr error) int {
	var protocolErr *ProtocolError
	code := CodeInvalid
	if errors.As(decodeErr, &protocolErr) {
		code = protocolErr.Code
	}

	// A checksum or checksum-field format failure has a trustworthy tag-9
	// boundary; consume exactly the candidate so the next frame is preserved.
	if code == CodeChecksumMismatch || code == CodeInvalidChecksum {
		return cand.end
	}

	// A contradictory tag 9 position can cut through the current message.
	// Resynchronize at the next canonical opening marker.
	if next := bytes.Index(d.buf[cand.start+1:], []byte(BeginPrefix)); next >= 0 {
		return cand.start + 1 + next
	}
	return cand.end
}
