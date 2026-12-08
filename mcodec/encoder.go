package mcodec

import "encoding/binary"

// EncodeBinary serializes a binary frame to wire bytes. The returned slice is
// freshly allocated and owned by the caller. A non-positive maxFrameSize
// disables the size check.
func EncodeBinary(b *BinaryFrame, maxFrameSize int) ([]byte, error) {
	if b == nil {
		return nil, ErrInvalidMetaArgument
	}
	bodyLen := len(b.Extras) + len(b.Key) + len(b.Value)
	if bodyLen > 0x7fffffff-binaryHeaderLen {
		return nil, ErrFrameTooLarge
	}
	total := binaryHeaderLen + bodyLen
	if maxFrameSize > 0 && total > maxFrameSize {
		return nil, ErrFrameTooLarge
	}
	if len(b.Extras) > 255 || len(b.Key) > 65535 {
		return nil, ErrInvalidMetaArgument
	}

	out := make([]byte, total)
	magic := b.Magic
	if magic == 0 {
		if b.Kind == KindResponse {
			magic = 0x81
		} else {
			magic = 0x80
		}
	}
	out[0] = magic
	out[1] = b.Opcode
	binary.BigEndian.PutUint16(out[2:4], uint16(len(b.Key)))
	out[4] = uint8(len(b.Extras))
	out[5] = b.DataType
	if b.Kind == KindResponse {
		binary.BigEndian.PutUint16(out[6:8], b.Status)
	} else {
		binary.BigEndian.PutUint16(out[6:8], b.VBucketID)
	}
	binary.BigEndian.PutUint32(out[8:12], uint32(bodyLen))
	binary.BigEndian.PutUint32(out[12:16], b.Opaque)
	binary.BigEndian.PutUint64(out[16:24], b.CAS)

	off := binaryHeaderLen
	off += copy(out[off:], b.Extras)
	off += copy(out[off:], b.Key)
	copy(out[off:], b.Value)
	return out, nil
}

// MetaRequest builds a request MetaFrame from a command verb, key and flag
// tokens. A "ms" frame with value tokens also carries a value block.
func MetaRequest(command, key string, flags []string, value []byte) (*MetaFrame, error) {
	return buildMeta(KindRequest, []byte(command), [][]byte{[]byte(key)}, flags, value)
}

// MetaResponse builds a response MetaFrame. args carries positional arguments
// such as the VA datlen; value supplies a value block for "VA".
func MetaResponse(command string, args [][]byte, flags []string, value []byte) (*MetaFrame, error) {
	return buildMeta(KindResponse, []byte(command), args, flags, value)
}

func buildMeta(kind FrameKind, command []byte, args [][]byte, flags []string, value []byte) (*MetaFrame, error) {
	frame := &MetaFrame{Kind: kind, Command: command}
	if kind == KindRequest {
		if len(args) < 1 {
			return nil, ErrInvalidMetaArgument
		}
		frame.Key = args[0]
		if string(command) == "ms" {
			frame.Args = append(frame.Args, []byte(itoa(len(value))))
		}
	} else {
		frame.Args = append(frame.Args, args...)
	}
	if value != nil {
		frame.Value = value
	}
	for _, raw := range flags {
		if len(raw) == 0 || raw[0] >= 128 {
			return nil, ErrMalformedFlag
		}
		token := MetaToken{Flag: raw[0], Raw: []byte(raw)}
		if flagKnown(kind, token.Flag) {
			token.Arity = flagArity(kind, token.Flag)
		} else {
			token.Arity = ArityFlex
		}
		if len(raw) > 1 {
			token.Value = []byte(raw[1:])
		}
		if token.Arity == ArityNone && len(raw) != 1 {
			return nil, ErrMalformedFlag
		}
		frame.Flags = append(frame.Flags, token)
	}
	return frame, nil
}

// EncodeMeta serializes a MetaFrame to wire bytes, including the CRLF line and
// any value block. A non-positive maxFrameSize disables the size check.
func EncodeMeta(m *MetaFrame, maxFrameSize int) ([]byte, error) {
	if m == nil {
		return nil, ErrInvalidMetaArgument
	}
	lineLen := len(m.Command)
	if m.Kind == KindRequest {
		lineLen += 1 + len(m.Key)
		for _, a := range m.Args {
			lineLen += 1 + len(a)
		}
	} else if string(m.Command) == "EN" {
		if m.Message != nil {
			lineLen += 1 + len(m.Message)
		}
	} else {
		for _, a := range m.Args {
			lineLen += 1 + len(a)
		}
	}
	for _, t := range m.Flags {
		lineLen += 1 + len(t.Raw)
	}

	total := lineLen + 2
	if m.Value != nil {
		total += len(m.Value) + 2
	}
	if maxFrameSize > 0 && total > maxFrameSize {
		return nil, ErrFrameTooLarge
	}

	out := make([]byte, 0, total)
	out = append(out, m.Command...)
	if m.Kind == KindRequest {
		out = append(out, ' ')
		out = append(out, m.Key...)
		for _, a := range m.Args {
			out = append(out, ' ')
			out = append(out, a...)
		}
	} else if string(m.Command) == "EN" {
		if m.Message != nil {
			out = append(out, ' ')
			out = append(out, m.Message...)
		}
	} else {
		for _, a := range m.Args {
			out = append(out, ' ')
			out = append(out, a...)
		}
	}
	for _, t := range m.Flags {
		out = append(out, ' ')
		out = append(out, t.Raw...)
	}
	out = append(out, '\r', '\n')
	if m.Value != nil {
		out = append(out, m.Value...)
		out = append(out, '\r', '\n')
	}
	return out, nil
}

// EncodeFrame dispatches a Frame to its protocol-specific encoder.
func EncodeFrame(f *Frame, maxFrameSize int) ([]byte, error) {
	if f == nil {
		return nil, ErrInvalidMetaArgument
	}
	switch f.Protocol {
	case ProtocolBinary:
		return EncodeBinary(f.Binary, maxFrameSize)
	case ProtocolMeta:
		return EncodeMeta(f.Meta, maxFrameSize)
	default:
		return nil, ErrUnknownCommand
	}
}

func itoa(n int) string {
	if n == 0 {
		return "0"
	}
	var buf [24]byte
	i := len(buf)
	for n > 0 {
		i--
		buf[i] = byte('0' + n%10)
		n /= 10
	}
	return string(buf[i:])
}
