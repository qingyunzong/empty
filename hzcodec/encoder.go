package hzcodec

import (
	"encoding/binary"
	"io"
)

// validateMessage enforces the same state machine used by the Decoder and
// returns the serialized wire size of m.
func validateMessage(m Message, c Config) (int, error) {
	if len(m) == 0 {
		return 0, &Error{Op: "encode", Err: ErrMessage}
	}

	depth := 0
	total := 0
	finalSeen := false

	for i, f := range m {
		if finalSeen {
			return 0, &Error{Op: "encode", Offset: int64(total), Err: ErrMessage}
		}
		flags := f.Flags
		if flags&^knownFlagMask != 0 {
			return 0, &Error{Op: "encode", Offset: int64(total), Err: ErrFlags}
		}

		isBegin := flags&FlagBegin != 0
		isEnd := flags&FlagEnd != 0
		contentLen := len(f.Content)

		if isBegin || isEnd {
			if flags != FlagBegin && flags != FlagEnd {
				return 0, &Error{Op: "encode", Offset: int64(total), Err: ErrEmptyFrame}
			}
			if contentLen != 0 {
				return 0, &Error{Op: "encode", Offset: int64(total), Err: ErrEmptyFrame}
			}
			if isBegin {
				if depth >= c.MaxDepth {
					return 0, &Error{Op: "encode", Offset: int64(total), Err: ErrDepth}
				}
				depth++
			} else {
				if depth == 0 {
					return 0, &Error{Op: "encode", Offset: int64(total), Err: ErrGroup}
				}
				depth--
			}
		} else {
			if contentLen == 0 {
				return 0, &Error{Op: "encode", Offset: int64(total), Err: ErrEmptyFrame}
			}
			if flags&FlagUnfragmented != 0 && i > 0 {
				return 0, &Error{Op: "encode", Offset: int64(total), Err: ErrFlags}
			}
		}

		frameLen := HeaderLen + contentLen
		if frameLen > c.MaxMessageSize {
			return 0, &Error{Op: "encode", Offset: int64(total), Err: ErrFrameLength}
		}
		total += frameLen
		if total > c.MaxMessageSize {
			return 0, &Error{Op: "encode", Offset: int64(total), Err: ErrMessageSize}
		}
		if flags&FlagFinal != 0 {
			if isBegin || isEnd {
				return 0, &Error{Op: "encode", Offset: int64(total), Err: ErrFlags}
			}
			if depth != 0 {
				return 0, &Error{Op: "encode", Offset: int64(total), Err: ErrGroup}
			}
			finalSeen = true
		}
	}

	if !finalSeen {
		return 0, &Error{Op: "encode", Offset: int64(total), Err: ErrMessage}
	}
	return total, nil
}

// EncodeMessage validates m and returns its serialized wire bytes.
func EncodeMessage(m Message, opts ...Option) ([]byte, error) {
	c, err := resolveConfig(opts)
	if err != nil {
		return nil, err
	}
	total, err := validateMessage(m, c)
	if err != nil {
		return nil, err
	}
	out := make([]byte, 0, total)
	return appendFrames(out, m), nil
}

// EncodeInto validates m and appends its serialized wire bytes to dst,
// returning the extended slice. It allocates only when dst lacks capacity.
func EncodeInto(dst []byte, m Message, opts ...Option) ([]byte, error) {
	c, err := resolveConfig(opts)
	if err != nil {
		return dst, err
	}
	if _, err := validateMessage(m, c); err != nil {
		return dst, err
	}
	return appendFrames(dst, m), nil
}

// StreamEncoder writes framed messages to an io.Writer while applying the same
// limits and validation as EncodeMessage. A StreamEncoder keeps no mutable
// stream state beyond configuration and is safe for concurrent use.
type StreamEncoder struct {
	w   io.Writer
	cfg Config
}

// NewStreamEncoder creates a StreamEncoder targeting w.
func NewStreamEncoder(w io.Writer, opts ...Option) (*StreamEncoder, error) {
	c, err := resolveConfig(opts)
	if err != nil {
		return nil, err
	}
	return &StreamEncoder{w: w, cfg: c}, nil
}

// WriteMessage validates and writes one complete message.
func (e *StreamEncoder) WriteMessage(m Message) error {
	buf, err := EncodeMessage(m,
		WithMaxMessageSize(e.cfg.MaxMessageSize),
		WithMaxDepth(e.cfg.MaxDepth),
	)
	if err != nil {
		return err
	}
	_, err = e.w.Write(buf)
	return err
}

func appendFrames(dst []byte, m Message) []byte {
	for _, f := range m {
		frameLen := HeaderLen + len(f.Content)
		var header [HeaderLen]byte
		binary.BigEndian.PutUint32(header[0:4], uint32(frameLen))
		binary.BigEndian.PutUint16(header[4:6], f.Flags)
		dst = append(dst, header[:]...)
		dst = append(dst, f.Content...)
	}
	return dst
}
