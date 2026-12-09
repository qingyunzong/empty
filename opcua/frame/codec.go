package frame

import (
	"encoding/binary"
	"fmt"
	"io"
)

// TypeMinimumSize is the smallest legal MessageSize per MessageType after
// structural parsing (header + mandatory fixed fields, with zero-length
// length-prefixed fields).
const (
	minHELSize   = HeaderSize + 5*4 + 4     // 8 + ProtocolVersion/buffers/limits + EndpointUrl length prefix
	minACKSize   = HeaderSize + 5*4         // 28
	minERRSize   = HeaderSize + 2*4 + 4     // 8 + ProtocolVersion + Error + Reason length prefix
	minMSGSize   = HeaderSize + 4 + 8 + 4   // header + SecureChannelId + SequenceHeader + SecurityTokenId
	minOPNSize   = HeaderSize + 4 + 8 + 3*4 // + asymmetric header three length prefixes
	minCLOSize   = minMSGSize
	minAbortSize = minMSGSize + 4 + 4 // token header + abort Error + abort Reason length prefix
)

// DecodeFrame validates and parses one complete frame from buf.
//
// buf must contain at least the 8-byte header; when len(buf) is smaller than
// the declared MessageSize it returns an error wrapping ErrTruncatedFrame so a
// streaming caller can accumulate more bytes. On success it returns the parsed
// Frame and n == int(MessageSize).
//
// The returned Frame references buf for Payload and certificate bytes; copy
// it with Clone if buf will be reused. DecodeFrame never mutates buf.
func DecodeFrame(buf []byte, limits Limits) (Frame, int, error) {
	lim := limits.normalized()
	if len(buf) < HeaderSize {
		return Frame{}, 0, fmt.Errorf("%w: need %d bytes, have %d",
			ErrShortHeader, HeaderSize, len(buf))
	}

	rawType := buf[0:3]
	chunk := ChunkType(buf[3])
	size := binary.LittleEndian.Uint32(buf[4:8])

	mt, ok := parseType(rawType)
	if !ok {
		return Frame{}, 0, fmt.Errorf("%w: %q (bytes % x)", ErrUnknownMessageType, string(rawType), rawType)
	}
	if chunk != ChunkIntermediate && chunk != ChunkFinal && chunk != ChunkAbort {
		return Frame{}, 0, fmt.Errorf("%w: 0x%02X at offset 3 for %s", ErrBadChunkType, byte(chunk), mt)
	}
	if !ComboAllowed(mt, chunk) {
		return Frame{}, 0, fmt.Errorf("%w: %s frame IsFinal=%q; only 'F' is permitted for this MessageType",
			ErrIllegalCombination, mt, byte(chunk))
	}

	if size < HeaderSize {
		return Frame{}, 0, &SizeError{Size: size, Min: HeaderSize, Max: lim.MaxFrameSize, Kind: "small"}
	}
	if size > lim.MaxFrameSize {
		return Frame{}, 0, &SizeError{Size: size, Min: HeaderSize, Max: lim.MaxFrameSize, Kind: "large"}
	}
	if uint64(len(buf)) < uint64(size) {
		return Frame{}, 0, fmt.Errorf("%w: declared MessageSize=%d but only %d bytes available",
			ErrTruncatedFrame, size, len(buf))
	}

	f := Frame{MessageType: mt, ChunkType: chunk, MessageSize: size}
	body := buf[HeaderSize:size]
	off := 0

	var err error
	switch mt {
	case TypeHello:
		if size < minHELSize {
			return Frame{}, 0, fmt.Errorf("%w: HEL MessageSize=%d below structural minimum %d",
				ErrBodyTooShort, size, minHELSize)
		}
		f.Hello, off, err = parseHello(body, off, lim)
		if err != nil {
			return Frame{}, 0, err
		}
		if off != len(body) {
			return Frame{}, 0, trailingError(mt, chunk, len(body), off)
		}
	case TypeAcknowledge:
		if size < minACKSize {
			return Frame{}, 0, fmt.Errorf("%w: ACK MessageSize=%d below exact size %d",
				ErrBodyTooShort, size, minACKSize)
		}
		f.Ack, off, err = parseAck(body, off)
		if err != nil {
			return Frame{}, 0, err
		}
		if off != len(body) {
			return Frame{}, 0, trailingError(mt, chunk, len(body), off)
		}
	case TypeError:
		if size < minERRSize {
			return Frame{}, 0, fmt.Errorf("%w: ERR MessageSize=%d below structural minimum %d",
				ErrBodyTooShort, size, minERRSize)
		}
		f.Error, off, err = parseErrorBody(body, off, lim.MaxReasonLength)
		if err != nil {
			return Frame{}, 0, err
		}
		if off != len(body) {
			return Frame{}, 0, trailingError(mt, chunk, len(body), off)
		}
	case TypeMessage:
		if chunk == ChunkAbort {
			if size < minAbortSize {
				return Frame{}, 0, fmt.Errorf("%w: MSG/A MessageSize=%d below abort minimum %d",
					ErrBodyTooShort, size, minAbortSize)
			}
		} else if size < minMSGSize {
			return Frame{}, 0, fmt.Errorf("%w: MSG/%c MessageSize=%d below secure header minimum %d",
				ErrBodyTooShort, chunk, size, minMSGSize)
		}
		off, err = parseSecurePrefix(&f, body, off, false, lim)
		if err != nil {
			return Frame{}, 0, err
		}
		if chunk == ChunkAbort {
			f.Abort, off, err = parseAbortBody(body, off, lim.MaxReasonLength)
			if err != nil {
				return Frame{}, 0, err
			}
			if off != len(body) {
				return Frame{}, 0, trailingError(mt, chunk, len(body), off)
			}
		} else {
			// C/F chunks carry opaque service/secured bytes after the token header.
			f.Payload = body[off:]
		}
	case TypeOpenSecureChannel:
		if size < minOPNSize {
			return Frame{}, 0, fmt.Errorf("%w: OPN MessageSize=%d below asymmetric header minimum %d",
				ErrBodyTooShort, size, minOPNSize)
		}
		off, err = parseSecurePrefix(&f, body, off, true, lim)
		if err != nil {
			return Frame{}, 0, err
		}
		f.Payload = body[off:]
	case TypeCloseSecureChannel:
		if size < minCLOSize {
			return Frame{}, 0, fmt.Errorf("%w: CLO MessageSize=%d below secure header minimum %d",
				ErrBodyTooShort, size, minCLOSize)
		}
		off, err = parseSecurePrefix(&f, body, off, false, lim)
		if err != nil {
			return Frame{}, 0, err
		}
		f.Payload = body[off:]
	}
	return f, int(size), nil
}

func trailingError(mt MessageType, chunk ChunkType, bodyLen, consumed int) error {
	return fmt.Errorf("%w: %s/%c frame declares %d body bytes but parser consumed %d",
		ErrTrailingBytes, mt, byte(chunk), bodyLen, consumed)
}

func parseType(raw []byte) (MessageType, bool) {
	switch string(raw) {
	case string(TypeHello):
		return TypeHello, true
	case string(TypeAcknowledge):
		return TypeAcknowledge, true
	case string(TypeError):
		return TypeError, true
	case string(TypeMessage):
		return TypeMessage, true
	case string(TypeOpenSecureChannel):
		return TypeOpenSecureChannel, true
	case string(TypeCloseSecureChannel):
		return TypeCloseSecureChannel, true
	default:
		return "", false
	}
}

// readU32LE reads a little-endian UInt32 at off.
func readU32LE(b []byte, off int, field string) (uint32, int, error) {
	if off < 0 || off+4 > len(b) {
		return 0, off, fmt.Errorf("%w: %s needs 4 bytes at offset %d, body has %d",
			ErrBodyTooShort, field, off, len(b))
	}
	return binary.LittleEndian.Uint32(b[off:]), off + 4, nil
}

// readLengthPrefixed reads an OPC UA String/ByteString: Int32 length prefix
// followed by that many bytes. Length -1 is a null value (reported as
// null=true and empty data); lengths below -1 or overrunning b are errors.
// maxLen <= 0 disables the configured cap check beyond the frame boundary.
func readLengthPrefixed(b []byte, off int, field string, maxLen int) (data []byte, next int, null bool, err error) {
	length32, next, err := readI32LE(b, off, field+".length")
	if err != nil {
		return nil, off, false, err
	}
	if length32 == -1 {
		return nil, next, true, nil
	}
	if length32 < -1 {
		return nil, next, false, &LengthError{
			Field: field, Length: length32, Offset: off, FrameLen: len(b), Max: maxLen,
			Reason: "length prefix is neither -1 (null) nor non-negative",
		}
	}
	length := int(length32)
	if maxLen > 0 && length > maxLen {
		return nil, next, false, &LengthError{
			Field: field, Length: length32, Offset: off, FrameLen: len(b), Max: maxLen,
			Reason: "payload exceeds configured field cap",
		}
	}
	if next+length > len(b) {
		return nil, next, false, &LengthError{
			Field: field, Length: length32, Offset: off, FrameLen: len(b), Max: maxLen,
			Reason: "length prefix runs past end of frame",
		}
	}
	return b[next : next+length], next + length, false, nil
}

func readI32LE(b []byte, off int, field string) (int32, int, error) {
	v, next, err := readU32LE(b, off, field)
	if err != nil {
		return 0, off, err
	}
	return int32(v), next, nil
}

func parseHello(b []byte, off int, lim Limits) (*HelloBody, int, error) {
	if len(b) < minHELSize-HeaderSize {
		return nil, off, fmt.Errorf("%w: HEL body requires at least %d bytes, have %d",
			ErrBodyTooShort, minHELSize-HeaderSize, len(b))
	}
	h := &HelloBody{}
	var err error
	if h.ProtocolVersion, off, err = readU32LE(b, off, "HEL.ProtocolVersion"); err != nil {
		return nil, off, err
	}
	if h.ReceiveBufferSize, off, err = readU32LE(b, off, "HEL.ReceiveBufferSize"); err != nil {
		return nil, off, err
	}
	if h.SendBufferSize, off, err = readU32LE(b, off, "HEL.SendBufferSize"); err != nil {
		return nil, off, err
	}
	if h.MaxMessageSize, off, err = readU32LE(b, off, "HEL.MaxMessageSize"); err != nil {
		return nil, off, err
	}
	if h.MaxChunkCount, off, err = readU32LE(b, off, "HEL.MaxChunkCount"); err != nil {
		return nil, off, err
	}
	url, next, _, err := readLengthPrefixed(b, off, "HEL.EndpointUrl", lim.MaxEndpointURLLength)
	if err != nil {
		return nil, off, err
	}
	h.EndpointURL = string(url)
	return h, next, nil
}

func parseAck(b []byte, off int) (*AckBody, int, error) {
	if len(b) < minACKSize-HeaderSize {
		return nil, off, fmt.Errorf("%w: ACK body requires exactly %d bytes, have %d",
			ErrBodyTooShort, minACKSize-HeaderSize, len(b))
	}
	a := &AckBody{}
	var err error
	if a.ProtocolVersion, off, err = readU32LE(b, off, "ACK.ProtocolVersion"); err != nil {
		return nil, off, err
	}
	if a.ReceiveBufferSize, off, err = readU32LE(b, off, "ACK.ReceiveBufferSize"); err != nil {
		return nil, off, err
	}
	if a.SendBufferSize, off, err = readU32LE(b, off, "ACK.SendBufferSize"); err != nil {
		return nil, off, err
	}
	if a.MaxMessageSize, off, err = readU32LE(b, off, "ACK.MaxMessageSize"); err != nil {
		return nil, off, err
	}
	if a.MaxChunkCount, off, err = readU32LE(b, off, "ACK.MaxChunkCount"); err != nil {
		return nil, off, err
	}
	return a, off, nil
}

func parseErrorBody(b []byte, off int, reasonMax int) (*ErrorBody, int, error) {
	if len(b) < minERRSize-HeaderSize {
		return nil, off, fmt.Errorf("%w: ERR body requires at least %d bytes, have %d",
			ErrBodyTooShort, minERRSize-HeaderSize, len(b))
	}
	e := &ErrorBody{}
	var err error
	if e.ProtocolVersion, off, err = readU32LE(b, off, "ERR.ProtocolVersion"); err != nil {
		return nil, off, err
	}
	if e.Code, off, err = readU32LE(b, off, "ERR.Error"); err != nil {
		return nil, off, err
	}
	reason, next, _, err := readLengthPrefixed(b, off, "ERR.Reason", reasonMax)
	if err != nil {
		return nil, off, err
	}
	e.Reason = string(reason)
	return e, next, nil
}

// parseSecurePrefix parses SecureChannelId + SequenceHeader and the security
// header (symmetric SecurityTokenId for MSG/CLO, asymmetric extension for OPN).
func parseSecurePrefix(f *Frame, b []byte, off int, asymmetric bool, lim Limits) (int, error) {
	var err error
	if f.SecureChannelID, off, err = readU32LE(b, off, "SecureChannelId"); err != nil {
		return off, err
	}
	if f.SequenceNumber, off, err = readU32LE(b, off, "SequenceHeader.SequenceNumber"); err != nil {
		return off, err
	}
	if f.RequestID, off, err = readU32LE(b, off, "SequenceHeader.RequestId"); err != nil {
		return off, err
	}
	if asymmetric {
		a := &AsymmetricSecurityHeader{}
		uri, next, _, err := readLengthPrefixed(b, off, "OPN.SecurityPolicyUri", lim.MaxStringLength)
		if err != nil {
			return off, err
		}
		a.SecurityPolicyURI = string(uri)
		off = next
		cert, next, _, err := readLengthPrefixed(b, off, "OPN.SenderCertificate", lim.MaxStringLength)
		if err != nil {
			return off, err
		}
		a.SenderCertificate = cert
		off = next
		thumb, next, _, err := readLengthPrefixed(b, off, "OPN.ReceiverCertificateThumbprint", lim.MaxStringLength)
		if err != nil {
			return off, err
		}
		a.ReceiverCertificateThumbprint = thumb
		off = next
		f.Asym = a
		return off, nil
	}
	if f.SecurityTokenID, off, err = readU32LE(b, off, "SecurityHeader.SecurityTokenId"); err != nil {
		return off, err
	}
	return off, nil
}

func parseAbortBody(b []byte, off int, reasonMax int) (*AbortBody, int, error) {
	a := &AbortBody{}
	var err error
	if a.Code, off, err = readU32LE(b, off, "Abort.Error"); err != nil {
		return nil, off, err
	}
	reason, next, _, err := readLengthPrefixed(b, off, "Abort.Reason", reasonMax)
	if err != nil {
		return nil, off, err
	}
	a.Reason = string(reason)
	return a, next, nil
}

// AppendFrame appends the encoded representation of f to dst and returns the
// extended slice. It validates the same matrix and limits as DecodeFrame, so
// an illegal frame can never be serialized. The MessageSize field is filled
// in automatically and includes the 8-byte header.
func AppendFrame(dst []byte, f Frame, limits Limits) ([]byte, error) {
	lim := limits.normalized()

	mt := f.MessageType
	chunk := f.ChunkType
	if !knownType(mt) {
		return dst, fmt.Errorf("%w: %q", ErrUnknownMessageType, string(mt))
	}
	if chunk != ChunkIntermediate && chunk != ChunkFinal && chunk != ChunkAbort {
		return dst, fmt.Errorf("%w: 0x%02X", ErrBadChunkType, byte(chunk))
	}
	if !ComboAllowed(mt, chunk) {
		return dst, fmt.Errorf("%w: %s IsFinal=%q", ErrIllegalCombination, mt, byte(chunk))
	}

	start := len(dst)
	dst = append(dst, byte(mt[0]), byte(mt[1]), byte(mt[2]), byte(chunk), 0, 0, 0, 0)

	var err error
	switch mt {
	case TypeHello:
		if f.Hello == nil {
			return dst, fmt.Errorf("opcua/frame: %s frame requires HelloBody", mt)
		}
		dst = appendU32LE(dst, f.Hello.ProtocolVersion)
		dst = appendU32LE(dst, f.Hello.ReceiveBufferSize)
		dst = appendU32LE(dst, f.Hello.SendBufferSize)
		dst = appendU32LE(dst, f.Hello.MaxMessageSize)
		dst = appendU32LE(dst, f.Hello.MaxChunkCount)
		dst, err = appendString(dst, f.Hello.EndpointURL, lim.MaxEndpointURLLength, "HEL.EndpointUrl")
	case TypeAcknowledge:
		if f.Ack == nil {
			return dst, fmt.Errorf("opcua/frame: %s frame requires AckBody", mt)
		}
		dst = appendU32LE(dst, f.Ack.ProtocolVersion)
		dst = appendU32LE(dst, f.Ack.ReceiveBufferSize)
		dst = appendU32LE(dst, f.Ack.SendBufferSize)
		dst = appendU32LE(dst, f.Ack.MaxMessageSize)
		dst = appendU32LE(dst, f.Ack.MaxChunkCount)
	case TypeError:
		if f.Error == nil {
			return dst, fmt.Errorf("opcua/frame: %s frame requires ErrorBody", mt)
		}
		dst = appendU32LE(dst, f.Error.ProtocolVersion)
		dst = appendU32LE(dst, f.Error.Code)
		dst, err = appendString(dst, f.Error.Reason, lim.MaxReasonLength, "ERR.Reason")
	case TypeMessage:
		dst, err = appendSecurePrefix(dst, f, false, lim)
		if err != nil {
			return dst, err
		}
		if chunk == ChunkAbort {
			if f.Abort == nil {
				return dst, fmt.Errorf("opcua/frame: MSG/'A' frame requires AbortBody")
			}
			dst = appendU32LE(dst, f.Abort.Code)
			dst, err = appendString(dst, f.Abort.Reason, lim.MaxReasonLength, "Abort.Reason")
		} else {
			dst = append(dst, f.Payload...)
		}
	case TypeOpenSecureChannel:
		dst, err = appendSecurePrefix(dst, f, true, lim)
		if err != nil {
			return dst, err
		}
		dst = append(dst, f.Payload...)
	case TypeCloseSecureChannel:
		dst, err = appendSecurePrefix(dst, f, false, lim)
		if err != nil {
			return dst, err
		}
		dst = append(dst, f.Payload...)
	}
	if err != nil {
		return dst, err
	}

	total := len(dst) - start
	if total < HeaderSize {
		return dst, &SizeError{Size: uint32(total), Min: HeaderSize, Max: lim.MaxFrameSize, Kind: "small"}
	}
	if uint64(total) > uint64(lim.MaxFrameSize) {
		return dst, &SizeError{Size: uint32(total), Min: HeaderSize, Max: lim.MaxFrameSize, Kind: "large"}
	}
	binary.LittleEndian.PutUint32(dst[start+4:start+8], uint32(total))
	return dst, nil
}

func knownType(mt MessageType) bool {
	switch mt {
	case TypeHello, TypeAcknowledge, TypeError, TypeMessage, TypeOpenSecureChannel, TypeCloseSecureChannel:
		return len(mt) == 3
	default:
		return false
	}
}

func appendU32LE(dst []byte, v uint32) []byte {
	var buf [4]byte
	binary.LittleEndian.PutUint32(buf[:], v)
	return append(dst, buf[:]...)
}

// appendString writes an OPC UA String as Int32 byte length + UTF-8 bytes.
// A Go string always encodes as a non-null value (length >= 0); nil byte
// slices are encoded as null ByteString via appendBytes.
func appendString(dst []byte, s string, maxLen int, field string) ([]byte, error) {
	if maxLen > 0 && len(s) > maxLen {
		return dst, &LengthError{
			Field: field, Length: int32(len(s)), Max: maxLen,
			Reason: "string exceeds configured cap",
		}
	}
	dst = appendU32LE(dst, uint32(len(s)))
	return append(dst, s...), nil
}

func appendBytes(dst []byte, b []byte, maxLen int, field string) ([]byte, error) {
	if b == nil {
		return appendU32LE(dst, 0xFFFFFFFF), nil // null: length prefix -1
	}
	if maxLen > 0 && len(b) > maxLen {
		return dst, &LengthError{Field: field, Length: int32(len(b)), Max: maxLen, Reason: "byte string exceeds cap"}
	}
	dst = appendU32LE(dst, uint32(len(b)))
	return append(dst, b...), nil
}

func appendSecurePrefix(dst []byte, f Frame, asymmetric bool, lim Limits) ([]byte, error) {
	dst = appendU32LE(dst, f.SecureChannelID)
	dst = appendU32LE(dst, f.SequenceNumber)
	dst = appendU32LE(dst, f.RequestID)
	if asymmetric {
		if f.Asym == nil {
			f.Asym = &AsymmetricSecurityHeader{}
		}
		var err error
		dst, err = appendString(dst, f.Asym.SecurityPolicyURI, lim.MaxStringLength, "OPN.SecurityPolicyUri")
		if err != nil {
			return dst, err
		}
		dst, err = appendBytes(dst, f.Asym.SenderCertificate, lim.MaxStringLength, "OPN.SenderCertificate")
		if err != nil {
			return dst, err
		}
		dst, err = appendBytes(dst, f.Asym.ReceiverCertificateThumbprint, lim.MaxStringLength, "OPN.ReceiverCertificateThumbprint")
		if err != nil {
			return dst, err
		}
		return dst, nil
	}
	return appendU32LE(dst, f.SecurityTokenID), nil
}

// Codec is a stateless, goroutine-safe frame codec bound to fixed Limits.
// A Codec value (or *Codec) may be shared by many goroutines; all methods
// only read the immutable limits and operate on caller-provided buffers.
type Codec struct {
	limits Limits
}

// NewCodec creates a Codec with the given limits (zero fields are defaulted).
func NewCodec(limits Limits) *Codec {
	return &Codec{limits: limits.normalized()}
}

// Limits returns the normalized limits in effect.
func (c *Codec) Limits() Limits { return c.limits }

// Decode parses one complete frame from buf.
func (c *Codec) Decode(buf []byte) (Frame, int, error) {
	return DecodeFrame(buf, c.limits)
}

// Append encodes f and appends it to dst.
func (c *Codec) Append(dst []byte, f Frame) ([]byte, error) {
	return AppendFrame(dst, f, c.limits)
}

// Encode writes one encoded frame to w. It is a convenience wrapper around
// AppendFrame; for concurrent writes to a shared io.Writer use Writer.
func (c *Codec) Encode(w io.Writer, f Frame) error {
	b, err := AppendFrame(nil, f, c.limits)
	if err != nil {
		return err
	}
	_, err = w.Write(b)
	return err
}

// EncodeFrame is a package-level convenience encoding into a fresh buffer.
func EncodeFrame(f Frame, limits Limits) ([]byte, error) {
	return AppendFrame(nil, f, limits)
}
