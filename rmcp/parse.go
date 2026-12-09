package rmcp

import "fmt"

// Parse decodes and strictly validates one RMCP/RMCP+ datagram. It is the
// primary entry point for a UDP management service: pass the exact UDP
// payload received on port 623.
//
// Parse is stateless and safe for concurrent use. On any malformed input it
// returns a *ValidationError (wrapping ErrMalformed) and never panics.
func Parse(datagram []byte, opts ...Option) (*Packet, error) {
	cfg := DefaultConfig()
	applyOptions(&cfg, opts)
	if err := cfg.validate(); err != nil {
		return nil, err
	}
	if len(datagram) == 0 {
		return nil, newError(CodeTruncated, 0, "rmcp_header", "empty datagram")
	}
	if len(datagram) > cfg.MaxMessageSize {
		return nil, &ValidationError{
			Code:   CodeOversized,
			Offset: 0,
			Field:  "datagram",
			Value:  uint64(len(datagram)),
			Limit:  uint64(cfg.MaxMessageSize),
			Detail: "datagram exceeds configured maximum message size",
		}
	}
	if len(datagram) < 4 {
		return nil, &ValidationError{
			Code:   CodeTruncated,
			Offset: len(datagram),
			Field:  "rmcp_header",
			Detail: fmt.Sprintf("RMCP header requires 4 bytes, got %d", len(datagram)),
		}
	}

	version := datagram[0]
	reserved := datagram[1]
	sequence := datagram[2]
	classByte := datagram[3]

	if version != RMCPVersion {
		return nil, &ValidationError{
			Code:   CodeBadVersion,
			Offset: 0,
			Field:  "version",
			Value:  uint64(version),
			Limit:  uint64(RMCPVersion),
			Detail: "RMCP Version must be 0x06; 0x06 is also the ASF class code and must not be used as a class selector",
		}
	}
	if cfg.CheckRMCPReserved && reserved != RMCPReservedByte {
		return nil, &ValidationError{
			Code:   CodeBadReserved,
			Offset: 1,
			Field:  "reserved",
			Value:  uint64(reserved),
			Limit:  0,
			Detail: "RMCP Reserved byte must be 0x00",
		}
	}
	if cfg.CheckClassReservedBits && classByte&ClassReservedMask != 0 {
		return nil, &ValidationError{
			Code:   CodeBadClassBits,
			Offset: 3,
			Field:  "message_class",
			Value:  uint64(classByte),
			Detail: "Message Class bits 6:5 are reserved and must be zero",
		}
	}

	ack := classByte&ClassACKFlag != 0
	class := ClassCode(classByte & ClassCodeMask)
	rmcpHeader := RMCPHeader{
		Version:   version,
		Reserved:  reserved,
		Sequence:  sequence,
		ClassByte: classByte,
		ACK:       ack,
		Class:     class,
	}

	if ack {
		if cfg.CheckLengthClosure && len(datagram) != 4 {
			return nil, &ValidationError{
				Code:   CodeLengthMismatch,
				Offset: 4,
				Field:  "rmcp_ack",
				Value:  uint64(len(datagram)),
				Limit:  4,
				Detail: "RMCP ACK message must contain only the 4-byte RMCP header",
			}
		}
		return &Packet{Raw: datagram, RMCP: rmcpHeader}, nil
	}

	switch class {
	case ClassASF:
		return parseASF(datagram, rmcpHeader, cfg)
	case ClassIPMI:
		return parseRMCPPlus(datagram, rmcpHeader, cfg)
	case ClassOEM:
		return &Packet{
			Raw:     datagram,
			RMCP:    rmcpHeader,
			Payload: datagram[4:],
			Body:    datagram[4:],
		}, nil
	default:
		return nil, &ValidationError{
			Code:   CodeUnknownClass,
			Offset: 3,
			Field:  "message_class",
			Value:  uint64(class),
			Detail: fmt.Sprintf("Message Class code %d is reserved/unknown (valid: 6=ASF, 7=IPMI/RMCP+, 8=OEM)", class),
		}
	}
}

// ParseDatagram is the explicit UDP-oriented alias for Parse.
func ParseDatagram(datagram []byte, opts ...Option) (*Packet, error) {
	return Parse(datagram, opts...)
}

// Validate reports whether datagram passes the same strict checks as Parse.
func Validate(datagram []byte, opts ...Option) error {
	_, err := Parse(datagram, opts...)
	return err
}

// parseASF decodes a class-6 ASF/RMCP message. The ASF header is 9 bytes:
// IANA Enterprise Number (4), Type (1), Tag (1), Reserved (1), Data Length
// (2), followed by Data of Data Length bytes.
func parseASF(datagram []byte, rmcp RMCPHeader, cfg Config) (*Packet, error) {
	const asfHeaderSize = 9
	if len(datagram) < 4+asfHeaderSize {
		return nil, &ValidationError{
			Code:   CodeTruncated,
			Offset: len(datagram),
			Field:  "asf_header",
			Detail: fmt.Sprintf("ASF header requires %d bytes after RMCP, got %d", asfHeaderSize, maxInt(0, len(datagram)-4)),
		}
	}
	enterprise := readUint32BE(datagram[4:8])
	msgType := datagram[8]
	tag := datagram[9]
	reserved := datagram[10]
	dataLength := int(readUint16BE(datagram[11:13]))

	if cfg.CheckASFEnterprise && enterprise != ASFEnterpriseNumber {
		return nil, &ValidationError{
			Code:   CodeBadASFEnterprise,
			Offset: 4,
			Field:  "enterprise",
			Value:  uint64(enterprise),
			Limit:  uint64(ASFEnterpriseNumber),
			Detail: "ASF RMCP payload must use the DMTF ASF IANA Enterprise Number 4542 (0x000011BE)",
		}
	}
	if cfg.CheckRMCPReserved && reserved != 0x00 {
		return nil, &ValidationError{
			Code:   CodeBadReserved,
			Offset: 10,
			Field:  "asf_reserved",
			Value:  uint64(reserved),
			Limit:  0,
			Detail: "ASF header Reserved byte must be 0x00",
		}
	}

	expectedTotal := 4 + asfHeaderSize + dataLength
	if dataLength > cfg.MaxMessageSize || expectedTotal > len(datagram) {
		return nil, &ValidationError{
			Code:   CodeLengthMismatch,
			Offset: 11,
			Field:  "asf_data_length",
			Value:  uint64(dataLength),
			Limit:  uint64(len(datagram) - (4 + asfHeaderSize)),
			Detail: "ASF Data Length extends beyond the datagram",
		}
	}
	if cfg.CheckLengthClosure && len(datagram) != expectedTotal {
		return nil, &ValidationError{
			Code:   CodeLengthMismatch,
			Offset: 11,
			Field:  "asf_data_length",
			Value:  uint64(len(datagram)),
			Limit:  uint64(expectedTotal),
			Detail: "ASF Data Length does not close the datagram exactly",
		}
	}

	dataStart := 4 + asfHeaderSize
	asf := &ASFMessage{
		Enterprise: enterprise,
		Type:       msgType,
		Tag:        tag,
		Reserved:   reserved,
		Data:       datagram[dataStart : dataStart+dataLength],
	}
	return &Packet{
		Raw:     datagram,
		RMCP:    rmcp,
		ASF:     asf,
		Payload: asf.Data,
		Body:    asf.Data,
	}, nil
}

// parseRMCPPlus decodes a class-7 IPMI v2.0 RMCP+ message and validates the
// security trailer closure.
func parseRMCPPlus(datagram []byte, rmcp RMCPHeader, cfg Config) (*Packet, error) {
	if len(datagram) < FixedHeaderSize {
		return nil, &ValidationError{
			Code:   CodeTruncated,
			Offset: len(datagram),
			Field:  "rmcp_plus_session_header",
			Detail: fmt.Sprintf("RMCP+ fixed header requires %d bytes, got %d", FixedHeaderSize, len(datagram)),
		}
	}

	authType := datagram[4]
	payloadTypeByte := datagram[5]
	sessionID := readUint32BE(datagram[6:10])
	sessionSeq := readUint32BE(datagram[10:14])
	payloadLength := int(readUint16BE(datagram[14:16]))

	if cfg.CheckAuthTypeReservedNibble && authType&0xF0 != 0 {
		return nil, &ValidationError{
			Code:   CodeBadAuthType,
			Offset: 4,
			Field:  "auth_type_format",
			Value:  uint64(authType),
			Detail: "RMCP+ AuthType/Format high nibble is reserved and must be zero",
		}
	}

	encrypted := payloadTypeByte&PayloadEncryptFlag != 0
	authenticated := payloadTypeByte&PayloadAuthFlag != 0
	payloadType := PayloadType(payloadTypeByte & PayloadTypeMask)

	if !cfg.AllowUnknownPayloadType && !payloadType.Known() {
		return nil, &ValidationError{
			Code:   CodeBadPayloadType,
			Offset: 5,
			Field:  "payload_type",
			Value:  uint64(payloadType),
			Detail: fmt.Sprintf("payload type %d is not an assigned IPMI/RMCP+ type", payloadType),
		}
	}
	if cfg.CheckSetupFlags && payloadType.Setup() && (encrypted || authenticated) {
		return nil, &ValidationError{
			Code:   CodeFlagContradiction,
			Offset: 5,
			Field:  "payload_type_flags",
			Value:  uint64(payloadTypeByte),
			Detail: fmt.Sprintf("session setup payload %s (type 0x%02X) must not set encryption (0x80) or authentication (0x40) flags", payloadType, payloadType),
		}
	}

	areaLen := len(datagram) - FixedHeaderSize
	if payloadLength > areaLen {
		return nil, &ValidationError{
			Code:   CodeLengthMismatch,
			Offset: 14,
			Field:  "payload_length",
			Value:  uint64(payloadLength),
			Limit:  uint64(areaLen),
			Detail: "RMCP+ Payload Length exceeds the bytes remaining in the datagram",
		}
	}
	if cfg.CheckLengthClosure && payloadLength != areaLen {
		return nil, &ValidationError{
			Code:   CodeLengthMismatch,
			Offset: 14,
			Field:  "payload_length",
			Value:  uint64(areaLen),
			Limit:  uint64(payloadLength),
			Detail: "RMCP+ Payload Length does not exactly close the datagram (trailing or missing bytes)",
		}
	}

	// Safe because payloadLength <= areaLen was checked above.
	area := datagram[FixedHeaderSize : FixedHeaderSize+payloadLength]

	session := &SessionHeader{
		AuthType:        authType,
		PayloadTypeByte: payloadTypeByte,
		Encrypted:       encrypted,
		Authenticated:   authenticated,
		PayloadType:     payloadType,
		SessionID:       sessionID,
		Sequence:        sessionSeq,
		PayloadLength:   uint16(payloadLength),
	}

	pkt := &Packet{
		Raw:     datagram,
		RMCP:    rmcp,
		Session: session,
		Payload: area,
		Body:    area,
	}

	if !authenticated {
		if encrypted && cfg.ConfidentialityBlockSize > 0 && len(area)%cfg.ConfidentialityBlockSize != 0 {
			return nil, &ValidationError{
				Code:   CodeConfAlignment,
				Offset: FixedHeaderSize,
				Field:  "encrypted_payload",
				Value:  uint64(len(area)),
				Limit:  uint64(cfg.ConfidentialityBlockSize),
				Detail: "encrypted payload length is not a whole number of confidentiality blocks",
			}
		}
		return pkt, nil
	}

	frame, err := resolveTrailer(area, cfg, encrypted)
	if err != nil {
		return nil, err
	}
	pkt.Security = frame
	pkt.Body = frame.Data
	return pkt, nil
}

// resolveTrailer locates and validates the integrity trailer. With a pinned
// tag length it validates that exact placement; otherwise it probes the
// standard IPMI tag lengths.
func resolveTrailer(area []byte, cfg Config, encrypted bool) (*SecurityFrame, error) {
	if cfg.IntegrityTagLength > 0 {
		return buildTrailerFrame(area, cfg.IntegrityTagLength, cfg, encrypted)
	}
	if !cfg.AutoDetectIntegrityTag {
		return nil, newError(CodeInvalidOption, -1, "IntegrityTagLength", "authentication flag set but no integrity tag length configured and auto-detection disabled")
	}
	var lastErr error
	for _, tagLen := range StandardIntegrityTagLengths {
		frame, err := buildTrailerFrame(area, tagLen, cfg, encrypted)
		if err == nil {
			return frame, nil
		}
		lastErr = err
	}
	return nil, &ValidationError{
		Code:   CodeUnresolvedTrailer,
		Offset: FixedHeaderSize + len(area),
		Field:  "integrity_trailer",
		Detail: fmt.Sprintf("no standard integrity tag length %v closes the trailer; last error: %v", StandardIntegrityTagLengths, lastErr),
	}
}

// buildTrailerFrame validates trailer placement for a fixed Integrity Data
// length tagLen. Layout inside the payload area:
//
//	Data (variable; ciphertext when E=1)
//	Integrity Pad (IP bytes, fill 0xFF)
//	Integrity Pad Length (1 byte == IP)
//	Next Header (1 byte == 0x07)
//	Integrity Data (tagLen bytes)
func buildTrailerFrame(area []byte, tagLen int, cfg Config, encrypted bool) (*SecurityFrame, error) {
	length := len(area)
	if tagLen <= 0 {
		return nil, newError(CodeInvalidOption, -1, "integrity_tag_length", "tag length must be positive")
	}
	if length < tagLen+2 {
		return nil, &ValidationError{
			Code:   CodeTrailerTruncated,
			Offset: FixedHeaderSize + length,
			Field:  "integrity_trailer",
			Value:  uint64(length),
			Limit:  uint64(tagLen + 2),
			Detail: fmt.Sprintf("payload area %d bytes cannot hold %d-byte Integrity Data plus Pad Length and Next Header", length, tagLen),
		}
	}

	padLenPos := length - tagLen - 2
	nextHeaderPos := length - tagLen - 1
	tagStart := length - tagLen
	declaredPad := area[padLenPos]

	// Critical bounds guard: the declared pad count must fit before the
	// Pad Length byte. A large Pad Length would otherwise make the pad slice
	// start at a negative/out-of-range index and panic.
	if int(declaredPad) > padLenPos {
		return nil, &ValidationError{
			Code:   CodePadOverflow,
			Offset: FixedHeaderSize + padLenPos,
			Field:  "integrity_pad_length",
			Value:  uint64(declaredPad),
			Limit:  uint64(padLenPos),
			Detail: "declared Integrity Pad Length exceeds the bytes available before the Pad Length field",
		}
	}
	padStart := padLenPos - int(declaredPad)

	// Closure invariant: Data + Pad + PadLength(1) + NextHeader(1) is a
	// multiple of 4 (the fixed 12-byte session header is already 4-aligned and
	// integrity covers from the AuthType/Format byte). Equivalently
	// (length - tagLen) % 4 == 0.
	if cfg.CheckIntegrityAlignment && (length-tagLen)%4 != 0 {
		return nil, &ValidationError{
			Code:   CodePadClosure,
			Offset: FixedHeaderSize + padLenPos,
			Field:  "integrity_pad",
			Value:  uint64(length - tagLen),
			Limit:  4,
			Detail: "integrity padding does not close the 4-byte alignment",
		}
	}

	if cfg.RequireNextHeader && area[nextHeaderPos] != cfg.ExpectedNextHeader {
		return nil, &ValidationError{
			Code:   CodeBadNextHeader,
			Offset: FixedHeaderSize + nextHeaderPos,
			Field:  "next_header",
			Value:  uint64(area[nextHeaderPos]),
			Limit:  uint64(cfg.ExpectedNextHeader),
			Detail: "trailer Next Header does not match the IPMI/RMCP+ class marker",
		}
	}

	if cfg.CheckIntegrityPadFill && declaredPad > 0 {
		for i := padStart; i < padLenPos; i++ {
			if area[i] != IntegrityPadFill {
				return nil, &ValidationError{
					Code:   CodeBadPadByte,
					Offset: FixedHeaderSize + i,
					Field:  "integrity_pad",
					Value:  uint64(area[i]),
					Limit:  uint64(IntegrityPadFill),
					Detail: "Integrity Pad bytes must be filled with 0xFF",
				}
			}
		}
	}

	data := area[:padStart]
	if encrypted && cfg.ConfidentialityBlockSize > 0 && len(data)%cfg.ConfidentialityBlockSize != 0 {
		return nil, &ValidationError{
			Code:   CodeConfAlignment,
			Offset: FixedHeaderSize,
			Field:  "encrypted_payload",
			Value:  uint64(len(data)),
			Limit:  uint64(cfg.ConfidentialityBlockSize),
			Detail: "encrypted region before the integrity trailer is not block aligned",
		}
	}

	return &SecurityFrame{
		Encrypted:                encrypted,
		Authenticated:            true,
		Data:                     data,
		DataLength:               len(data),
		IntegrityPadLength:       declaredPad,
		IntegrityPad:             area[padStart:padLenPos],
		NextHeader:               area[nextHeaderPos],
		IntegrityData:            area[tagStart:],
		IntegrityTagLength:       tagLen,
		PadStart:                 padStart,
		PadLenPos:                padLenPos,
		NextHeaderPos:            nextHeaderPos,
		TagStart:                 tagStart,
		ConfidentialityBlockSize: cfg.ConfidentialityBlockSize,
	}, nil
}

func maxInt(a, b int) int {
	if a > b {
		return a
	}
	return b
}
