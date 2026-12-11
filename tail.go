package cyphal

import "fmt"

// TailByte is the final byte of every Cyphal/CAN transport frame.
type TailByte uint8

const (
	TailStartOfTransfer TailByte = 1 << 7
	TailEndOfTransfer   TailByte = 1 << 6
	TailToggle          TailByte = 1 << 5
	TailTransferIDMask  TailByte = 0x1F

	MaxTransferID = 31
)

// MakeTailByte constructs and validates a tail byte.
func MakeTailByte(start, end, toggle bool, transferID uint8) (TailByte, error) {
	if transferID > MaxTransferID {
		return 0, fmt.Errorf("%w: transfer ID %d", ErrInvalidTailByte, transferID)
	}
	if start && toggle {
		return 0, fmt.Errorf("%w: start-of-transfer frame has toggle set", ErrInvalidTailByte)
	}
	var t TailByte
	if start {
		t |= TailStartOfTransfer
	}
	if end {
		t |= TailEndOfTransfer
	}
	if toggle {
		t |= TailToggle
	}
	return t | TailByte(transferID), nil
}

// ParseTailByte decodes a tail byte. All 256 bit patterns are decodable; the
// transport state machine validates whether a pattern is legal in context.
func ParseTailByte(b byte) TailByte {
	return TailByte(b)
}

func (t TailByte) StartOfTransfer() bool { return t&TailStartOfTransfer != 0 }
func (t TailByte) EndOfTransfer() bool   { return t&TailEndOfTransfer != 0 }
func (t TailByte) ToggleBit() bool       { return t&TailToggle != 0 }
func (t TailByte) TransferID() uint8     { return uint8(t & TailTransferIDMask) }

// Validate checks context-independent tail-byte rules. A start-of-transfer
// frame must have toggle clear. Continuation frames require state-machine
// validation by the reassembler.
func (t TailByte) Validate() error {
	if t.StartOfTransfer() && t.ToggleBit() {
		return fmt.Errorf("%w: start-of-transfer frame has toggle set", ErrInvalidTailByte)
	}
	return nil
}

// SingleFrame reports whether the tail byte marks a complete single-frame
// transfer. The toggle bit is checked by the reassembler because a single
// frame with toggle set is malformed.
func (t TailByte) SingleFrame() bool {
	return t.StartOfTransfer() && t.EndOfTransfer()
}

func (t TailByte) String() string {
	return fmt.Sprintf("tail{sot=%t eot=%t toggle=%t tid=%d}",
		t.StartOfTransfer(), t.EndOfTransfer(), t.ToggleBit(), t.TransferID())
}
