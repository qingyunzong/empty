package ccsds

import "fmt"

// Working-memory defaults. These bounds make the package safe for a stream
// whose input chunks and retained reassembly state are adversarial.
const (
	// DefaultMaxMessageSize caps one reassembled logical Packet Data Field.
	DefaultMaxMessageSize = 32 << 10

	// DefaultMaxPendingBytes caps payload bytes retained across all active APIDs.
	DefaultMaxPendingBytes = 48 << 10

	// DefaultMaxActiveAPIDs caps concurrently open segmentation state machines.
	DefaultMaxActiveAPIDs = 32

	// MaxWorkingMemoryBudget documents the requested single-stream ceiling.
	// The default payload accounting and bounded copy peaks stay below it.
	MaxWorkingMemoryBudget = 128 << 10
)

// Config controls strict validation and bounded reassembly resources.
type Config struct {
	// MaxDataFieldSize is the largest accepted wire Packet Data Field. The
	// CCSDS hard maximum is MaxDataFieldSize (65536).
	MaxDataFieldSize int

	// MinSecondaryHeaderLength is the minimum data-field size required when
	// SecondaryHeaderFlag is set. CCSDS does not encode secondary-header
	// length in the primary header; missions supply this policy.
	MinSecondaryHeaderLength int

	// SecondaryHeaderMinLength optionally overrides MinSecondaryHeaderLength
	// for specific APIDs.
	SecondaryHeaderMinLength map[uint16]int

	// MaxMessageSize is the maximum concatenated size of one segmented message.
	MaxMessageSize int

	// MaxPendingBytes is the total copied payload retained by open transfers.
	MaxPendingBytes int

	// MaxActiveAPIDs is the maximum number of APIDs with an open first segment.
	MaxActiveAPIDs int

	// DisableDuplicateDetection turns off adjacent 14-bit count duplication.
	// Detection is enabled by default.
	DisableDuplicateDetection bool

	// DisableSequenceGapCheck turns off modular gap/loss rejection. Reassembly
	// state transitions remain strict. Gap checking is enabled by default.
	DisableSequenceGapCheck bool
}

// DefaultConfig returns the strict, bounded production configuration.
func DefaultConfig() Config {
	return Config{
		MaxDataFieldSize:         MaxDataFieldSize,
		MinSecondaryHeaderLength: 1,
		MaxMessageSize:           DefaultMaxMessageSize,
		MaxPendingBytes:          DefaultMaxPendingBytes,
		MaxActiveAPIDs:           DefaultMaxActiveAPIDs,
	}
}

func (c Config) normalized() (Config, error) {
	out := c
	def := DefaultConfig()

	if out.MaxDataFieldSize == 0 {
		out.MaxDataFieldSize = def.MaxDataFieldSize
	}
	if out.MaxDataFieldSize < MinDataFieldSize || out.MaxDataFieldSize > MaxDataFieldSize {
		return Config{}, fmt.Errorf("%w: MaxDataFieldSize=%d", ErrInvalidConfig, out.MaxDataFieldSize)
	}
	if out.MinSecondaryHeaderLength < 0 || out.MinSecondaryHeaderLength > out.MaxDataFieldSize {
		return Config{}, fmt.Errorf("%w: MinSecondaryHeaderLength=%d", ErrInvalidConfig, out.MinSecondaryHeaderLength)
	}
	for apid, minimum := range out.SecondaryHeaderMinLength {
		if apid > APIDMask || minimum < 0 || minimum > out.MaxDataFieldSize {
			return Config{}, fmt.Errorf("%w: secondary header policy APID=%d length=%d",
				ErrInvalidConfig, apid, minimum)
		}
	}

	if out.MaxMessageSize == 0 {
		out.MaxMessageSize = def.MaxMessageSize
	}
	if out.MaxMessageSize < MinDataFieldSize {
		return Config{}, fmt.Errorf("%w: MaxMessageSize=%d", ErrInvalidConfig, out.MaxMessageSize)
	}
	if out.MaxPendingBytes == 0 {
		out.MaxPendingBytes = def.MaxPendingBytes
	}
	if out.MaxPendingBytes < out.MaxMessageSize {
		return Config{}, fmt.Errorf("%w: MaxPendingBytes=%d must be >= MaxMessageSize=%d",
			ErrInvalidConfig, out.MaxPendingBytes, out.MaxMessageSize)
	}
	if out.MaxActiveAPIDs == 0 {
		out.MaxActiveAPIDs = def.MaxActiveAPIDs
	}
	if out.MaxActiveAPIDs < 1 || out.MaxActiveAPIDs > APIDCount {
		return Config{}, fmt.Errorf("%w: MaxActiveAPIDs=%d", ErrInvalidConfig, out.MaxActiveAPIDs)
	}
	return out, nil
}
