package rsocket

import (
	"encoding/binary"
	"fmt"
)

type frameCursor struct {
	b   []byte
	pos int
}

func (c *frameCursor) ensure(n int) error {
	if n < 0 || c.pos+n > len(c.b) {
		return fmt.Errorf("%w: need %d bytes at offset %d, frame body has %d",
			ErrInvalidFrameBody, n, c.pos, len(c.b))
	}
	return nil
}

func (c *frameCursor) u16() (uint16, error) {
	if err := c.ensure(2); err != nil {
		return 0, err
	}
	value := binary.BigEndian.Uint16(c.b[c.pos:])
	c.pos += 2
	return value, nil
}

func (c *frameCursor) u24() (uint32, error) {
	if err := c.ensure(3); err != nil {
		return 0, err
	}
	value := readUint24(c.b[c.pos:])
	c.pos += 3
	return value, nil
}

func (c *frameCursor) u32() (uint32, error) {
	if err := c.ensure(4); err != nil {
		return 0, err
	}
	value := binary.BigEndian.Uint32(c.b[c.pos:])
	c.pos += 4
	return value, nil
}

func (c *frameCursor) u64() (uint64, error) {
	if err := c.ensure(8); err != nil {
		return 0, err
	}
	value := binary.BigEndian.Uint64(c.b[c.pos:])
	c.pos += 8
	return value, nil
}

func (c *frameCursor) take(n int) ([]byte, error) {
	if err := c.ensure(n); err != nil {
		return nil, err
	}
	value := c.b[c.pos : c.pos+n]
	c.pos += n
	return value, nil
}

func (c *frameCursor) remaining() []byte {
	return c.b[c.pos:]
}

func (c *frameCursor) exhausted() bool { return c.pos == len(c.b) }

// DecodeFrame decodes one complete RSocket frame without its TCP 24-bit length
// prefix. The returned frame owns copies of all byte slices.
func DecodeFrame(raw []byte) (*Frame, error) {
	if len(raw) < HeaderSize {
		return nil, fmt.Errorf("%w: got %d bytes", ErrShortHeader, len(raw))
	}

	owned := cloneBytes(raw)
	frame := &Frame{raw: owned}
	frame.StreamID = binary.BigEndian.Uint32(owned[:4])
	header := binary.BigEndian.Uint16(owned[4:HeaderSize])
	frame.Type = FrameType(header >> 10)
	frame.Flags = Flags(header & 0x03ff)

	if frame.Type == TypeReserved {
		return nil, ErrReservedFrameType
	}
	if err := validateStreamID(frame.Type, frame.StreamID); err != nil {
		return nil, err
	}
	if err := frame.decodeBody(owned[HeaderSize:]); err != nil {
		return nil, err
	}
	if err := frame.validateDecoded(); err != nil {
		return nil, err
	}
	return frame, nil
}

func validateStreamID(frameType FrameType, streamID uint32) error {
	if streamID&0x80000000 != 0 {
		return fmt.Errorf("%w: stream ID 0x%08X", ErrReservedStreamID, streamID)
	}

	switch frameType {
	case TypeSetup, TypeLease, TypeKeepalive, TypeMetadataPush, TypeResume, TypeResumeOK:
		if streamID != 0 {
			return fmt.Errorf("%w: %s requires stream ID 0, got %d",
				ErrInvalidStreamID, frameType, streamID)
		}
	case TypeRequestResponse, TypeRequestFNF, TypeRequestStream, TypeRequestChannel,
		TypeRequestN, TypeCancel, TypePayload:
		if streamID == 0 {
			return fmt.Errorf("%w: %s requires a nonzero stream ID",
				ErrInvalidStreamID, frameType)
		}
	}
	return nil
}

func readMetadataAndData(body []byte, flags Flags) (metadata []byte, data []byte, err error) {
	if flags&FlagMetadata == 0 {
		return nil, body, nil
	}
	if len(body) < LengthPrefixSize {
		return nil, nil, fmt.Errorf("%w: metadata flag set but %d body bytes remain",
			ErrMetadataLength, len(body))
	}
	metadataLength := int(readUint24(body[:LengthPrefixSize]))
	if metadataLength > len(body)-LengthPrefixSize {
		return nil, nil, fmt.Errorf("%w: declared %d metadata bytes, only %d available",
			ErrMetadataLength, metadataLength, len(body)-LengthPrefixSize)
	}
	metadata = body[LengthPrefixSize : LengthPrefixSize+metadataLength]
	data = body[LengthPrefixSize+metadataLength:]
	return metadata, data, nil
}

func (f *Frame) decodeBody(body []byte) error {
	cursor := &frameCursor{b: body}

	switch f.Type {
	case TypeSetup:
		setup := &SetupInfo{}
		var err error
		if setup.Major, err = cursor.u16(); err != nil {
			return err
		}
		if setup.Minor, err = cursor.u16(); err != nil {
			return err
		}
		if setup.KeepaliveInterval, err = cursor.u32(); err != nil {
			return err
		}
		if setup.MaxLifetime, err = cursor.u32(); err != nil {
			return err
		}
		if f.Flags&FlagSetupResume != 0 {
			tokenLength, err := cursor.u16()
			if err != nil {
				return err
			}
			if setup.ResumeToken, err = cursor.take(int(tokenLength)); err != nil {
				return err
			}
		}
		mimeLength, err := cursor.u16()
		if err != nil {
			return err
		}
		metadataMIME, err := cursor.take(int(mimeLength))
		if err != nil {
			return err
		}
		setup.MetadataMIMEType = string(metadataMIME)

		mimeLength, err = cursor.u16()
		if err != nil {
			return err
		}
		dataMIME, err := cursor.take(int(mimeLength))
		if err != nil {
			return err
		}
		setup.DataMIMEType = string(dataMIME)

		if f.Flags&FlagMetadata != 0 {
			metadataLength, err := cursor.u24()
			if err != nil {
				return err
			}
			if setup.Metadata, err = cursor.take(int(metadataLength)); err != nil {
				return fmt.Errorf("%w: setup metadata: %v", ErrMetadataLength, err)
			}
		}
		setup.Data = cursor.remaining()
		f.Setup = setup
		return nil

	case TypeLease:
		var err error
		if f.LeaseRequests, err = cursor.u32(); err != nil {
			return err
		}
		if f.LeaseTTL, err = cursor.u32(); err != nil {
			return err
		}
		if f.Flags&FlagMetadata != 0 {
			metadataLength, err := cursor.u24()
			if err != nil {
				return err
			}
			if f.Metadata, err = cursor.take(int(metadataLength)); err != nil {
				return fmt.Errorf("%w: lease metadata: %v", ErrMetadataLength, err)
			}
		}
		if !cursor.exhausted() {
			return fmt.Errorf("%w: trailing bytes after LEASE fields", ErrInvalidFrameBody)
		}
		return nil

	case TypeKeepalive:
		position, err := cursor.u64()
		if err != nil {
			return err
		}
		f.Position = position
		f.Data = cursor.remaining()
		return nil

	case TypeRequestResponse, TypeRequestFNF, TypePayload, TypeMetadataPush:
		metadata, data, err := readMetadataAndData(body, f.Flags)
		if err != nil {
			return err
		}
		f.Metadata = metadata
		f.Data = data
		return nil

	case TypeRequestStream, TypeRequestChannel:
		requestN, err := cursor.u32()
		if err != nil {
			return err
		}
		f.RequestN = requestN
		metadata, data, err := readMetadataAndData(cursor.remaining(), f.Flags)
		if err != nil {
			return err
		}
		f.Metadata = metadata
		f.Data = data
		return nil

	case TypeRequestN:
		requestN, err := cursor.u32()
		if err != nil {
			return err
		}
		f.RequestN = requestN
		if !cursor.exhausted() {
			return fmt.Errorf("%w: REQUEST_N must contain exactly one 32-bit demand", ErrInvalidFrameBody)
		}
		return nil

	case TypeCancel:
		if len(body) != 0 {
			return fmt.Errorf("%w: CANCEL must have an empty body", ErrInvalidFrameBody)
		}
		return nil

	case TypeError:
		errorCode, err := cursor.u32()
		if err != nil {
			return err
		}
		f.ErrorCode = ErrorCode(errorCode)
		f.Data = cursor.remaining()
		return nil

	case TypeResume:
		resume := &ResumeInfo{}
		var err error
		if resume.Major, err = cursor.u16(); err != nil {
			return err
		}
		if resume.Minor, err = cursor.u16(); err != nil {
			return err
		}
		tokenLength, err := cursor.u16()
		if err != nil {
			return err
		}
		if resume.ResumeToken, err = cursor.take(int(tokenLength)); err != nil {
			return err
		}
		if resume.FirstAvailableClientPosition, err = cursor.u64(); err != nil {
			return err
		}
		if resume.LastReceivedServerPosition, err = cursor.u64(); err != nil {
			return err
		}
		if !cursor.exhausted() {
			return fmt.Errorf("%w: trailing bytes after RESUME fields", ErrInvalidFrameBody)
		}
		f.Resume = resume
		f.Position = resume.FirstAvailableClientPosition
		f.Position2 = resume.LastReceivedServerPosition
		return nil

	case TypeResumeOK:
		position, err := cursor.u64()
		if err != nil {
			return err
		}
		f.Position = position
		if !cursor.exhausted() {
			return fmt.Errorf("%w: RESUME_OK must contain one 64-bit position", ErrInvalidFrameBody)
		}
		return nil

	case TypeExtension:
		extendedType, err := cursor.u32()
		if err != nil {
			return err
		}
		f.ExtendedType = extendedType
		metadata, data, err := readMetadataAndData(cursor.remaining(), f.Flags)
		if err != nil {
			return err
		}
		f.Metadata = metadata
		f.Data = data
		return nil

	default:
		// Reserved-but-unassigned type values and unknown future types are kept
		// opaque so a forwarding proxy can preserve them when permitted.
		f.Data = body
		return nil
	}
}

func (f *Frame) validateDecoded() error {
	switch f.Type {
	case TypeRequestStream, TypeRequestChannel, TypeRequestN:
		if f.RequestN == 0 || f.RequestN > MaxDemand {
			return fmt.Errorf("%w: %s demand %d", ErrInvalidDemand, f.Type, f.RequestN)
		}
	case TypeSetup:
		if f.Setup == nil {
			return fmt.Errorf("%w: SETUP missing decoded fields", ErrInvalidFrameBody)
		}
	}
	if f.Flags > 0x03ff {
		return fmt.Errorf("%w: 0x%04X", ErrInvalidFlags, uint16(f.Flags))
	}
	return nil
}
