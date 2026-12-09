package rmcp

import (
	"encoding/binary"
	"fmt"
)

// SignFunc computes the Integrity Data (MAC/truncated digest) over the exact
// bytes covered by the IPMI integrity algorithm: the AuthType/Format field
// through the Next Header field (datagram offsets 4 .. tag start). The
// service supplies the keyed HMAC (or other negotiated integrity algorithm).
type SignFunc func(covered []byte) ([]byte, error)

// Builder constructs a validated RMCP+ datagram with correct bit flags and
// pad closure. It is safe to reuse a Builder value to build several packets
// only if no field is mutated concurrently; for concurrent builds use a
// separate Builder per goroutine or call Build on an immutable template.
type Builder struct {
	// Sequence is the RMCP Sequence Number (0xFF requests no RMCP ACK).
	Sequence uint8
	// AuthType is the RMCP+ AuthType/Format byte; use AuthTypeNone (0x00).
	AuthType uint8
	// PayloadType is the 6-bit RMCP+ payload type number.
	PayloadType PayloadType
	// Encrypted sets the 0x80 Payload Type flag. Body must then be the
	// already-padded ciphertext (use AppendConfidentialityPadding then encrypt).
	Encrypted bool
	// Authenticated sets the 0x40 Payload Type flag and adds the integrity
	// trailer.
	Authenticated bool
	// SessionID is the RMCP+ Session ID.
	SessionID uint32
	// SequenceNumber is the RMCP+ Session Sequence Number.
	SequenceNumber uint32
	// Body is the payload content before the integrity pad/trailer: the IPMI
	// message, RAKP/Open-Session body, SOL data, or ciphertext.
	Body []byte
	// IntegrityTag is an explicit Integrity Data value. When empty and
	// Authenticated is true, Signer is invoked.
	IntegrityTag []byte
	// Signer produces the Integrity Data over the covered bytes.
	Signer SignFunc
	// NextHeader overrides the configured Next Header value (default 0x07).
	NextHeader uint8
}

// Build serializes the builder into a complete RMCP datagram and validates the
// resulting framing against cfg. The returned slice is freshly allocated.
func (b *Builder) Build(opts ...Option) ([]byte, error) {
	if b == nil {
		return nil, newError(CodeInvalidOption, -1, "builder", "nil Builder")
	}
	cfg := DefaultConfig()
	applyOptions(&cfg, opts)
	if err := cfg.validate(); err != nil {
		return nil, err
	}
	if b.NextHeader != 0 {
		cfg.ExpectedNextHeader = b.NextHeader
		cfg.RequireNextHeader = true
	}
	if cfg.CheckSetupFlags && b.PayloadType.Setup() && (b.Encrypted || b.Authenticated) {
		return nil, &ValidationError{
			Code:   CodeFlagContradiction,
			Offset: 5,
			Field:  "payload_type_flags",
			Detail: fmt.Sprintf("session setup payload %s (type 0x%02X) must not set encryption/authentication flags", b.PayloadType, b.PayloadType),
		}
	}

	pkt := make([]byte, 0, FixedHeaderSize+len(b.Body)+8+len(b.IntegrityTag))

	// RMCP header: version 0x06, reserved 0x00, sequence, class 0x07.
	pkt = append(pkt, RMCPVersion, RMCPReservedByte, b.Sequence, byte(ClassIPMI)&ClassCodeMask)

	// RMCP+ session header (12 bytes), Payload Length patched later.
	pkt = append(pkt, b.AuthType)
	flagsByte := byte(b.PayloadType) & PayloadTypeMask
	if b.Encrypted {
		flagsByte |= PayloadEncryptFlag
	}
	if b.Authenticated {
		flagsByte |= PayloadAuthFlag
	}
	pkt = append(pkt, flagsByte)
	pkt = appendUint32BE(pkt, b.SessionID)
	pkt = appendUint32BE(pkt, b.SequenceNumber)
	lengthPos := len(pkt)
	pkt = append(pkt, 0x00, 0x00) // Payload Length placeholder
	bodyStart := len(pkt)         // always FixedHeaderSize

	if !b.Authenticated {
		if b.Encrypted && cfg.ConfidentialityBlockSize > 0 && len(b.Body)%cfg.ConfidentialityBlockSize != 0 {
			return nil, &ValidationError{
				Code:   CodeConfAlignment,
				Offset: bodyStart,
				Field:  "body",
				Value:  uint64(len(b.Body)),
				Limit:  uint64(cfg.ConfidentialityBlockSize),
				Detail: "encrypted body must be block aligned (pad the plaintext with AppendConfidentialityPadding before encryption)",
			}
		}
		pkt = append(pkt, b.Body...)
		return patchLength(pkt, lengthPos, len(pkt)-bodyStart, cfg.MaxMessageSize)
	}

	// Authenticated: append body, canonical 4-byte-closing integrity pad,
	// Pad Length and Next Header. The Payload Length field covers the whole
	// payload area including Integrity Data, while the integrity calculation
	// covers from AuthType/Format through Next Header -- including the final
	// Payload Length value -- so the length field must be finalized before
	// invoking the signer.
	pkt = append(pkt, b.Body...)
	padLength := IntegrityPadLength(len(b.Body))
	for i := 0; i < padLength; i++ {
		pkt = append(pkt, IntegrityPadFill)
	}
	pkt = append(pkt, byte(padLength))
	nextHeader := cfg.ExpectedNextHeader
	if nextHeader == 0 {
		nextHeader = NextHeaderIPMI
	}
	pkt = append(pkt, nextHeader)

	var tag []byte
	tagLength := 0
	switch {
	case len(b.IntegrityTag) > 0:
		tag = b.IntegrityTag
		tagLength = len(tag)
	case b.Signer != nil:
		if cfg.IntegrityTagLength <= 0 {
			return nil, newError(CodeInvalidOption, -1, "IntegrityTagLength", "a Signer-based authenticated build requires WithIntegrityTagLength so Payload Length can be closed before signing")
		}
		tagLength = cfg.IntegrityTagLength
	default:
		return nil, newError(CodeInvalidOption, -1, "IntegrityTag", "authenticated Builder requires IntegrityTag or Signer")
	}

	payloadLength := len(pkt) - bodyStart + tagLength
	if payloadLength > 0xFFFF {
		return nil, &ValidationError{
			Code:   CodeLengthMismatch,
			Offset: lengthPos,
			Field:  "payload_length",
			Value:  uint64(payloadLength),
			Limit:  0xFFFF,
			Detail: "RMCP+ Payload Length exceeds the 16-bit field",
		}
	}
	binary.BigEndian.PutUint16(pkt[lengthPos:lengthPos+2], uint16(payloadLength))

	if tag == nil {
		// Covered range is offsets 4..end of Next Header with the final
		// Payload Length in place, matching the IPMI integrity coverage rule.
		covered := append([]byte(nil), pkt[4:]...)
		signed, err := b.Signer(covered)
		if err != nil {
			return nil, fmt.Errorf("rmcp: integrity signer failed: %w", err)
		}
		tag = signed
		if len(tag) == 0 {
			return nil, newError(CodeInvalidOption, -1, "IntegrityTag", "signer returned an empty integrity tag")
		}
		if len(tag) != tagLength {
			return nil, &ValidationError{
				Code:   CodeInvalidOption,
				Offset: -1,
				Field:  "IntegrityTag",
				Value:  uint64(len(tag)),
				Limit:  uint64(tagLength),
				Detail: "signer tag length does not match the configured negotiated integrity tag length",
			}
		}
	} else if cfg.IntegrityTagLength > 0 && len(tag) != cfg.IntegrityTagLength {
		return nil, &ValidationError{
			Code:   CodeInvalidOption,
			Offset: -1,
			Field:  "IntegrityTag",
			Value:  uint64(len(tag)),
			Limit:  uint64(cfg.IntegrityTagLength),
			Detail: "integrity tag length does not match the configured negotiated tag length",
		}
	}
	pkt = append(pkt, tag...)
	if len(pkt) > cfg.MaxMessageSize {
		return nil, &ValidationError{
			Code:   CodeOversized,
			Offset: 0,
			Field:  "datagram",
			Value:  uint64(len(pkt)),
			Limit:  uint64(cfg.MaxMessageSize),
			Detail: "built datagram exceeds configured maximum message size",
		}
	}
	return pkt, nil
}

func patchLength(pkt []byte, lengthPos, payloadLength, maxSize int) ([]byte, error) {
	if payloadLength > 0xFFFF {
		return nil, &ValidationError{
			Code:   CodeLengthMismatch,
			Offset: lengthPos,
			Field:  "payload_length",
			Value:  uint64(payloadLength),
			Limit:  0xFFFF,
			Detail: "RMCP+ Payload Length exceeds the 16-bit field",
		}
	}
	if len(pkt) > maxSize {
		return nil, &ValidationError{
			Code:   CodeOversized,
			Offset: 0,
			Field:  "datagram",
			Value:  uint64(len(pkt)),
			Limit:  uint64(maxSize),
			Detail: "built datagram exceeds configured maximum message size",
		}
	}
	binary.BigEndian.PutUint16(pkt[lengthPos:lengthPos+2], uint16(payloadLength))
	return pkt, nil
}

// EncodeASF serializes an ASF class-6 message with the given RMCP sequence.
func EncodeASF(sequence uint8, msg *ASFMessage) ([]byte, error) {
	if msg == nil {
		return nil, newError(CodeInvalidOption, -1, "ASFMessage", "nil ASF message")
	}
	if len(msg.Data) > 0xFFFF {
		return nil, &ValidationError{
			Code:   CodeLengthMismatch,
			Field:  "asf_data_length",
			Value:  uint64(len(msg.Data)),
			Limit:  0xFFFF,
			Detail: "ASF Data Length exceeds the 16-bit field",
		}
	}
	pkt := make([]byte, 0, 4+9+len(msg.Data))
	pkt = append(pkt, RMCPVersion, RMCPReservedByte, sequence, byte(ClassASF)&ClassCodeMask)
	pkt = msg.AppendTo(pkt)
	return pkt, nil
}

// EncodeACK serializes a header-only RMCP ACK for the given class and the
// sequence number being acknowledged.
func EncodeACK(ackSequence uint8, class ClassCode) []byte {
	return []byte{RMCPVersion, RMCPReservedByte, ackSequence, ClassACKFlag | (byte(class) & ClassCodeMask)}
}

// IntegrityPadLength returns the canonical (smallest 0..3) Integrity Pad
// count that closes the 4-byte alignment for a payload Data region of
// bodyLen bytes, given the trailing Pad Length and Next Header bytes.
func IntegrityPadLength(bodyLen int) int {
	return (4 - (bodyLen+2)%4) % 4
}

// AppendConfidentialityPadding appends IPMI confidentiality padding to
// plaintext so that plaintext || pad || PadLength is a whole number of
// blockSize blocks. The returned slice is suitable for block-cipher encryption
// (AES-CBC-128 with blockSize 16). Pad bytes are zero-filled; the protocol
// permits arbitrary pad content.
func AppendConfidentialityPadding(plaintext []byte, blockSize int) []byte {
	if blockSize <= 0 {
		blockSize = AESBlockSize
	}
	padLength := (blockSize - (len(plaintext)+1)%blockSize) % blockSize
	out := make([]byte, 0, len(plaintext)+padLength+1)
	out = append(out, plaintext...)
	out = append(out, make([]byte, padLength)...)
	out = append(out, byte(padLength))
	return out
}

// UnpadConfidentiality validates and removes IPMI confidentiality padding from
// a decrypted block-aligned buffer. It returns the inner plaintext and the
// declared pad length.
func UnpadConfidentiality(padded []byte, blockSize int) (plaintext []byte, padLength int, err error) {
	if blockSize <= 0 {
		blockSize = AESBlockSize
	}
	if len(padded) == 0 || len(padded)%blockSize != 0 {
		return nil, 0, &ValidationError{
			Code:   CodeConfAlignment,
			Offset: 0,
			Field:  "confidentiality_plaintext",
			Value:  uint64(len(padded)),
			Limit:  uint64(blockSize),
			Detail: "decrypted confidentiality buffer must be non-empty and block aligned",
		}
	}
	declared := int(padded[len(padded)-1])
	if declared > MaxConfidentialityPadLength && blockSize == AESBlockSize {
		return nil, 0, &ValidationError{
			Code:   CodeConfPadLength,
			Offset: len(padded) - 1,
			Field:  "confidentiality_pad_length",
			Value:  uint64(declared),
			Limit:  uint64(MaxConfidentialityPadLength),
			Detail: "Confidentiality Pad Length must not exceed blockSize-1 (15 for AES-CBC-128)",
		}
	}
	if declared+1 > len(padded) {
		return nil, 0, &ValidationError{
			Code:   CodeConfPadLength,
			Offset: len(padded) - 1,
			Field:  "confidentiality_pad_length",
			Value:  uint64(declared),
			Limit:  uint64(len(padded) - 1),
			Detail: "Confidentiality Pad Length extends beyond the decrypted buffer",
		}
	}
	return padded[:len(padded)-1-declared], declared, nil
}

// ValidateConfidentialityPadding is the boolean-ish validation entry point
// used by services that decrypt without calling UnpadConfidentiality.
func ValidateConfidentialityPadding(padded []byte, blockSize int) error {
	_, _, err := UnpadConfidentiality(padded, blockSize)
	return err
}
