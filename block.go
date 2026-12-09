package coaptcp

import "fmt"

// Well-known Block option numbers.
const (
	Block1Number uint16 = 27
	Block2Number uint16 = 23
)

// BERT block sizes mandated by RFC 8323 Section 2.2.4: a power of two between
// 1024 and 2048 bytes inclusive. The two legal powers of two in that interval
// are therefore 1024 and 2048.
const (
	BERTMinBlockSize = 1024
	BERTMaxBlockSize = 2048
)

// BERTSZX is the reserved SZX value (7) that denotes a BERT block in a
// Block1/Block2 option.
const BERTSZX = 7

// Block is a decoded Block1 or Block2 option (RFC 7959) with the RFC 8323
// BERT interpretation applied when SZX == 7.
type Block struct {
	Number uint32
	More   bool
	SZX    uint8
}

// IsBERT reports whether the block uses the BERT SZX=7 form.
func (b Block) IsBERT() bool { return b.SZX == BERTSZX }

// Size returns the payload size represented by the block. For ordinary blocks
// it is 2^(SZX+4); for BERT blocks the size is not encoded in the option and
// zero is returned, callers must validate the negotiated size separately with
// ValidateBERTBlockSize.
func (b Block) Size() int {
	if b.IsBERT() {
		return 0
	}
	return 1 << (b.SZX + 4)
}

// ParseBlock decodes a 1..3 byte Block option value.
func ParseBlock(value []byte) (Block, error) {
	switch len(value) {
	case 1, 2, 3:
	default:
		return Block{}, fmt.Errorf("%w: value length %d out of 1..3", ErrInvalidBlock, len(value))
	}

	raw := uint32(0)
	for _, b := range value {
		raw = raw<<8 | uint32(b)
	}

	block := Block{
		SZX:    uint8(raw & 0x07),
		More:   raw&0x08 != 0,
		Number: raw >> 4,
	}

	if block.IsBERT() {
		// RFC 8323 Section 2.2.4: a BERT block option is always the 3-byte
		// form carrying the 16-bit NUM field. Shorter encodings (which could
		// only represent NUM < 16) and values whose NUM exceeds 16 bits are
		// malformed.
		if len(value) != 3 {
			return Block{}, fmt.Errorf("%w: BERT option must be 3 bytes, got %d", ErrInvalidBERT, len(value))
		}
		if block.Number > 0xFFFF {
			return Block{}, fmt.Errorf("%w: BERT NUM out of 16-bit range: %d", ErrInvalidBERT, block.Number)
		}
	}
	return block, nil
}

// EncodeBlock produces the canonical minimal option value. BERT blocks are
// always emitted in 3-byte form as required by RFC 8323.
func EncodeBlock(block Block) ([]byte, error) {
	if block.SZX > BERTSZX {
		return nil, fmt.Errorf("%w: SZX=%d", ErrInvalidBlock, block.SZX)
	}

	raw := block.Number << 4
	if block.More {
		raw |= 0x08
	}
	raw |= uint32(block.SZX)

	if block.IsBERT() {
		if block.Number > 0xFFFF {
			return nil, fmt.Errorf("%w: BERT NUM out of 16-bit range: %d", ErrInvalidBERT, block.Number)
		}
		out := make([]byte, 3)
		out[0] = byte(raw >> 16)
		out[1] = byte(raw >> 8)
		out[2] = byte(raw)
		return out, nil
	}

	switch {
	case raw <= 0xFF:
		return []byte{byte(raw)}, nil
	case raw <= 0xFFFF:
		return []byte{byte(raw >> 8), byte(raw)}, nil
	default:
		return []byte{byte(raw >> 16), byte(raw >> 8), byte(raw)}, nil
	}
}

// ValidateBERTBlockSize enforces RFC 8323 Section 2.2.4: the negotiated BERT
// block size must be a power of two in [1024, 2048].
func ValidateBERTBlockSize(size int) error {
	if size < BERTMinBlockSize || size > BERTMaxBlockSize || size&(size-1) != 0 {
		return fmt.Errorf("%w: block size %d is not a power of two in [%d,%d]",
			ErrInvalidBERT, size, BERTMinBlockSize, BERTMaxBlockSize)
	}
	return nil
}

// ValidateBERTBlock checks a BERT (SZX=7) block option against the structural
// RFC 8323 rules: 16-bit NUM and NUM aligned to blockSize/1024.
func ValidateBERTBlock(block Block, blockSize int) error {
	if !block.IsBERT() {
		return fmt.Errorf("%w: SZX=%d is not BERT", ErrInvalidBERT, block.SZX)
	}
	if err := ValidateBERTBlockSize(blockSize); err != nil {
		return err
	}
	if block.Number > 0xFFFF {
		return fmt.Errorf("%w: NUM=%d exceeds 16 bits", ErrInvalidBERT, block.Number)
	}
	stride := uint32(blockSize / BERTMinBlockSize)
	if block.Number%stride != 0 {
		return fmt.Errorf("%w: NUM=%d must be a multiple of %d for block size %d",
			ErrInvalidBERT, block.Number, stride, blockSize)
	}
	return nil
}

// ValidateBlock checks a non-BERT block: SZX range and size consistency.
func ValidateBlock(block Block) error {
	if block.SZX > 6 {
		return fmt.Errorf("%w: SZX=%d outside 0..6", ErrInvalidBlock, block.SZX)
	}
	return nil
}

// ValidateBERTTransfer applies the payload-level BERT rules for one message:
// blockSize must be a legal BERT size, the block option must be aligned, and
// the payload must be an integer multiple of blockSize while More is set. The
// final block (More=false) may be shorter than blockSize but must be non-empty
// unless the whole transfer has no payload, which the caller decides.
func ValidateBERTTransfer(block Block, blockSize int, payload []byte) error {
	if err := ValidateBERTBlock(block, blockSize); err != nil {
		return err
	}
	payloadLen := len(payload)
	if block.More {
		if payloadLen == 0 || payloadLen%blockSize != 0 {
			return fmt.Errorf("%w: More=1 payload %d is not a positive multiple of %d",
				ErrInvalidBERT, payloadLen, blockSize)
		}
		return nil
	}
	if payloadLen > blockSize {
		return fmt.Errorf("%w: final payload %d exceeds block size %d",
			ErrInvalidBERT, payloadLen, blockSize)
	}
	return nil
}

// ValidateMessageBlocks inspects every Block1/Block2 option in msg for
// structural validity. BERT payload alignment additionally requires the
// negotiated block size, which is not carried on the wire; use
// ValidateBERTTransfer for that check after negotiation.
func ValidateMessageBlocks(msg *Message) error {
	if msg == nil {
		return fmt.Errorf("%w: nil message", ErrInvalidBlock)
	}
	for _, opt := range msg.Options {
		if opt.Number != Block1Number && opt.Number != Block2Number {
			continue
		}
		block, err := ParseBlock(opt.Value)
		if err != nil {
			return err
		}
		if block.IsBERT() {
			if block.Number > 0xFFFF {
				return fmt.Errorf("%w: BERT NUM=%d", ErrInvalidBERT, block.Number)
			}
			continue
		}
		if err := ValidateBlock(block); err != nil {
			return err
		}
	}
	return nil
}
