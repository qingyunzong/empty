package rsocket

import (
	"fmt"
	"io"
	"math"
)

// Encode returns the complete RSocket frame, including the six-byte header but
// excluding the TCP 24-bit length prefix.
func (f *Frame) Encode() ([]byte, error) {
	return f.AppendRaw(nil)
}

// EncodeTCP returns the TCP transport representation: a three-byte big-endian
// length followed by the RSocket frame.
func (f *Frame) EncodeTCP() ([]byte, error) {
	raw, err := f.AppendRaw(nil)
	if err != nil {
		return nil, err
	}
	dst := make([]byte, 0, LengthPrefixSize+len(raw))
	dst = appendUint24(dst, uint32(len(raw)))
	return append(dst, raw...), nil
}

// AppendRaw appends the encoded RSocket frame to dst.
func (f *Frame) AppendRaw(dst []byte) ([]byte, error) {
	if f == nil {
		return nil, fmt.Errorf("rsocket: cannot encode nil frame")
	}
	if f.Type > TypeExtension {
		return nil, fmt.Errorf("%w: %d", ErrInvalidFrameType, f.Type)
	}
	if f.Flags > 0x03ff {
		return nil, fmt.Errorf("%w: 0x%04X", ErrInvalidFlags, uint16(f.Flags))
	}
	if f.StreamID&0x80000000 != 0 {
		return nil, fmt.Errorf("%w: stream ID 0x%08X", ErrReservedStreamID, f.StreamID)
	}
	if err := validateStreamID(f.Type, f.StreamID); err != nil {
		return nil, err
	}
	if err := f.validateForEncode(); err != nil {
		return nil, err
	}

	headerWord := uint16(f.Type&0x3f)<<10 | uint16(f.Flags)&0x03ff
	dst = appendUint32(dst, f.StreamID)
	dst = appendUint16(dst, headerWord)

	var err error
	dst, err = f.appendBody(dst)
	if err != nil {
		return nil, err
	}
	if len(dst) > MaxWireFrameLength {
		return nil, fmt.Errorf("%w: encoded frame length %d exceeds 24-bit maximum",
			ErrFrameTooLarge, len(dst))
	}
	return dst, nil
}

// AppendTCP appends the TCP length-prefixed representation to dst.
func (f *Frame) AppendTCP(dst []byte) ([]byte, error) {
	raw, err := f.AppendRaw(nil)
	if err != nil {
		return nil, err
	}
	dst = appendUint24(dst, uint32(len(raw)))
	return append(dst, raw...), nil
}

// WriteTo writes the TCP length-prefixed frame to w.
func (f *Frame) WriteTo(w io.Writer) (int64, error) {
	wire, err := f.EncodeTCP()
	if err != nil {
		return 0, err
	}
	n, err := w.Write(wire)
	return int64(n), err
}

func (f *Frame) validateForEncode() error {
	switch f.Type {
	case TypeRequestStream, TypeRequestChannel, TypeRequestN:
		if f.RequestN == 0 || f.RequestN > MaxDemand {
			return fmt.Errorf("%w: %s demand %d", ErrInvalidDemand, f.Type, f.RequestN)
		}
	case TypeSetup:
		if f.Setup == nil {
			return fmt.Errorf("%w: SETUP requires SetupInfo", ErrInvalidFrameBody)
		}
		if len(f.Setup.MetadataMIMEType) > math.MaxUint16 || len(f.Setup.DataMIMEType) > math.MaxUint16 {
			return fmt.Errorf("%w: SETUP MIME type is too long", ErrInvalidFrameBody)
		}
		if len(f.Setup.ResumeToken) > math.MaxUint16 {
			return fmt.Errorf("%w: SETUP resume token is too long", ErrInvalidFrameBody)
		}
	case TypeResume:
		if f.Resume == nil {
			return fmt.Errorf("%w: RESUME requires ResumeInfo", ErrInvalidFrameBody)
		}
		if len(f.Resume.ResumeToken) > math.MaxUint16 {
			return fmt.Errorf("%w: RESUME token is too long", ErrInvalidFrameBody)
		}
	}
	return nil
}

func (f *Frame) appendMetadataPayload(dst []byte) []byte {
	if f.Flags&FlagMetadata != 0 {
		dst = appendUint24(dst, uint32(len(f.Metadata)))
		dst = append(dst, f.Metadata...)
	}
	return append(dst, f.Data...)
}

func (f *Frame) appendBody(dst []byte) ([]byte, error) {
	switch f.Type {
	case TypeSetup:
		setup := f.Setup
		dst = appendUint16(dst, setup.Major)
		dst = appendUint16(dst, setup.Minor)
		dst = appendUint32(dst, setup.KeepaliveInterval)
		dst = appendUint32(dst, setup.MaxLifetime)
		if f.Flags&FlagSetupResume != 0 {
			dst = appendUint16(dst, uint16(len(setup.ResumeToken)))
			dst = append(dst, setup.ResumeToken...)
		}
		dst = appendUint16(dst, uint16(len(setup.MetadataMIMEType)))
		dst = append(dst, setup.MetadataMIMEType...)
		dst = appendUint16(dst, uint16(len(setup.DataMIMEType)))
		dst = append(dst, setup.DataMIMEType...)
		if f.Flags&FlagMetadata != 0 {
			dst = appendUint24(dst, uint32(len(setup.Metadata)))
			dst = append(dst, setup.Metadata...)
		}
		dst = append(dst, setup.Data...)
		return dst, nil

	case TypeLease:
		dst = appendUint32(dst, f.LeaseRequests)
		dst = appendUint32(dst, f.LeaseTTL)
		if f.Flags&FlagMetadata != 0 {
			dst = appendUint24(dst, uint32(len(f.Metadata)))
			dst = append(dst, f.Metadata...)
		}
		return dst, nil

	case TypeKeepalive:
		dst = appendUint64(dst, f.Position)
		return append(dst, f.Data...), nil

	case TypeRequestResponse, TypeRequestFNF, TypePayload, TypeMetadataPush:
		return f.appendMetadataPayload(dst), nil

	case TypeRequestStream, TypeRequestChannel:
		dst = appendUint32(dst, f.RequestN)
		return f.appendMetadataPayload(dst), nil

	case TypeRequestN:
		return appendUint32(dst, f.RequestN), nil

	case TypeCancel:
		return dst, nil

	case TypeError:
		dst = appendUint32(dst, uint32(f.ErrorCode))
		return append(dst, f.Data...), nil

	case TypeResume:
		resume := f.Resume
		dst = appendUint16(dst, resume.Major)
		dst = appendUint16(dst, resume.Minor)
		dst = appendUint16(dst, uint16(len(resume.ResumeToken)))
		dst = append(dst, resume.ResumeToken...)
		dst = appendUint64(dst, resume.FirstAvailableClientPosition)
		dst = appendUint64(dst, resume.LastReceivedServerPosition)
		return dst, nil

	case TypeResumeOK:
		return appendUint64(dst, f.Position), nil

	case TypeExtension:
		dst = appendUint32(dst, f.ExtendedType)
		return f.appendMetadataPayload(dst), nil

	case TypeReserved:
		return nil, ErrReservedFrameType

	default:
		return append(dst, f.Data...), nil
	}
}

// NewSetupFrame constructs a connection-level SETUP frame. Metadata and resume
// flags are enabled automatically when their payloads are non-empty.
func NewSetupFrame(setup SetupInfo, flags Flags) *Frame {
	if len(setup.Metadata) > 0 {
		flags |= FlagMetadata
	}
	if len(setup.ResumeToken) > 0 {
		flags |= FlagSetupResume
	}
	return &Frame{Type: TypeSetup, StreamID: 0, Flags: flags, Setup: &setup}
}

// NewPayloadFrame constructs a PAYLOAD frame.
func NewPayloadFrame(streamID uint32, flags Flags, metadata, data []byte) *Frame {
	if len(metadata) > 0 {
		flags |= FlagMetadata
	}
	return &Frame{
		StreamID: streamID,
		Type:     TypePayload,
		Flags:    flags,
		Metadata: metadata,
		Data:     data,
	}
}

// NewRequestResponseFrame constructs a REQUEST_RESPONSE frame.
func NewRequestResponseFrame(streamID uint32, metadata, data []byte, flags Flags) *Frame {
	if len(metadata) > 0 {
		flags |= FlagMetadata
	}
	return &Frame{StreamID: streamID, Type: TypeRequestResponse, Flags: flags, Metadata: metadata, Data: data}
}

// NewRequestStreamFrame constructs a REQUEST_STREAM frame with initial demand.
func NewRequestStreamFrame(streamID, initialRequestN uint32, metadata, data []byte, flags Flags) *Frame {
	if len(metadata) > 0 {
		flags |= FlagMetadata
	}
	return &Frame{
		StreamID: streamID,
		Type:     TypeRequestStream,
		Flags:    flags,
		RequestN: initialRequestN,
		Metadata: metadata,
		Data:     data,
	}
}

// NewRequestNFrame constructs a REQUEST_N flow-control frame.
func NewRequestNFrame(streamID, requestN uint32) *Frame {
	return &Frame{StreamID: streamID, Type: TypeRequestN, RequestN: requestN}
}

// NewKeepaliveFrame constructs a KEEPALIVE frame. Setting respond enables the
// one-bit response flag.
func NewKeepaliveFrame(position uint64, data []byte, respond bool) *Frame {
	var flags Flags
	if respond {
		flags |= FlagKeepaliveRespond
	}
	return &Frame{StreamID: 0, Type: TypeKeepalive, Flags: flags, Position: position, Data: data}
}

// NewErrorFrame constructs an ERROR frame. StreamID zero denotes a connection error.
func NewErrorFrame(streamID uint32, code ErrorCode, data []byte) *Frame {
	return &Frame{StreamID: streamID, Type: TypeError, ErrorCode: code, Data: data}
}
