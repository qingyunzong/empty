package drda

import (
	"encoding/binary"
	"io"
)

// ParseFrame decodes one complete DSS image. The input must contain exactly
// the frame described by its LL field; use ParseStream or Decoder for a byte
// stream containing multiple frames.
func ParseFrame(data []byte, options ...Option) (*Frame, error) {
	return parseFrame(data, configFromOptions(options))
}

func parseFrame(data []byte, cfg Config) (*Frame, error) {
	cfg = cfg.normalized()
	if len(data) < HeaderSize {
		return nil, protocolError(CodeDSSLengthTooShort, 0,
			"at least six DSSHDR bytes are required")
	}

	declaredLength := int(binary.BigEndian.Uint16(data[0:2]))
	if declaredLength < MinDSSLength {
		return nil, protocolError(CodeDSSLengthTooShort, 0,
			"DSS LL must be at least six")
	}
	if declaredLength > cfg.MaxFrameLength {
		return nil, protocolError(CodeDSSLengthMismatch, 0,
			"DSS LL exceeds configured maximum")
	}
	if declaredLength != len(data) {
		if declaredLength > len(data) {
			return nil, wrapProtocolError(CodeDSSLengthMismatch, 0,
				"DSS LL exceeds supplied frame bytes", ErrTruncated)
		}
		return nil, protocolError(CodeDSSLengthMismatch, declaredLength,
			"ParseFrame received extra bytes after the DSS boundary")
	}

	if data[2] != Magic {
		return nil, protocolError(CodeBadMagic, 2,
			"expected 0xD0 at DSS magic position")
	}

	format := data[3]
	flags := FormatFlag(format)
	dssType := flags.Type()

	if cfg.StrictFormat && flags.Reserved() {
		return nil, protocolError(CodeReservedValueNotAllowed, 3,
			"DSSFMT reserved bit 0x80 is set")
	}
	if cfg.StrictFormat && !knownDSSType(dssType) {
		return nil, protocolError(CodeUnsupportedFormat, 3,
			"unknown DSS type in low nibble of DSSFMT")
	}

	correlationID := binary.BigEndian.Uint16(data[4:6])
	if cfg.RequireNonZeroCorrelation && dssType == DSSRequest && correlationID == 0 {
		return nil, protocolError(CodeInvalidCorrelator, 4,
			"request DSS correlation identifier must be nonzero")
	}

	frame := &Frame{
		Raw:           data,
		Length:        uint16(declaredLength),
		Magic:         data[2],
		Format:        format,
		Flags:         flags,
		Type:          dssType,
		CorrelationID: correlationID,
		Payload:       data[HeaderSize:declaredLength],
	}

	if cfg.ValidateDDM {
		objects, err := ParseDDMObjects(frame.Payload, HeaderSize, cfg)
		frame.Objects = objects
		if err != nil {
			return frame, err
		}
	}

	return frame, nil
}

func knownDSSType(t DSSType) bool {
	switch t {
	case DSSRequest, DSSReply, DSSObject, DSSObjectNoReplyRequired:
		return true
	default:
		return false
	}
}

// ParseStream decodes every length-delimited DSS in data and optionally runs
// stateful chain/correlation verification. It returns all frames decoded
// before the first error together with that error.
func ParseStream(data []byte, options ...Option) ([]*Frame, error) {
	cfg := configFromOptions(options)
	frames := make([]*Frame, 0)
	tracker := NewChainTracker(cfg)
	offset := 0
	var firstErr error

	for offset < len(data) {
		if len(data)-offset < HeaderSize {
			err := wrapProtocolError(CodeDSSLengthTooShort, offset,
				"trailing partial DSSHDR", ErrTruncated)
			return frames, err
		}

		declaredLength := int(binary.BigEndian.Uint16(data[offset : offset+2]))
		if declaredLength < MinDSSLength {
			err := protocolError(CodeDSSLengthTooShort, offset,
				"DSS LL must be at least six")
			if firstErr == nil {
				firstErr = err
			}
			break
		}
		end := offset + declaredLength
		if end > len(data) {
			err := wrapProtocolError(CodeDSSLengthMismatch, offset,
				"DSS frame is truncated by the end of input", ErrTruncated)
			return frames, err
		}

		frame, err := parseFrame(data[offset:end], cfg)
		if frame != nil {
			frame.Index = len(frames)
			frame.Offset = offset
			frames = append(frames, frame)
		}
		if err != nil && firstErr == nil {
			firstErr = err
		}

		if cfg.ValidateChaining && frame != nil {
			if chainErr := tracker.Observe(frame); chainErr != nil && firstErr == nil {
				firstErr = chainErr
			}
		}
		offset = end
	}

	if cfg.ValidateChaining {
		if err := tracker.Finish(); err != nil && firstErr == nil {
			firstErr = err
		}
	}
	return frames, firstErr
}

// VerifyBytes is the one-shot verification entry point.
func VerifyBytes(data []byte, options ...Option) error {
	_, err := ParseStream(data, options...)
	return err
}

// WriteFrame writes one frame to w using its exact encoded bytes.
func WriteFrame(w io.Writer, frame *Frame) error {
	if w == nil || frame == nil {
		return protocolError(CodeDSSLengthMismatch, 0, "writer and frame must be non-nil")
	}
	raw, err := frame.MarshalBinary()
	if err != nil {
		return err
	}
	n, err := w.Write(raw)
	if err != nil {
		return err
	}
	if n != len(raw) {
		return io.ErrShortWrite
	}
	return nil
}

// EncodeFrames concatenates frames into one byte slice.
func EncodeFrames(frames []*Frame) ([]byte, error) {
	var out []byte
	for _, frame := range frames {
		raw, err := frame.MarshalBinary()
		if err != nil {
			return out, err
		}
		out = append(out, raw...)
	}
	return out, nil
}

// IsProtocolError reports whether err is a *ProtocolError.
func IsProtocolError(err error) bool {
	_, ok := AsProtocolError(err)
	return ok
}
