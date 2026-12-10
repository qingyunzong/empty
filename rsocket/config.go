package rsocket

const (
	// DefaultMaxMemory is the default decoder retained-memory budget.
	DefaultMaxMemory = 4 << 20
	// DefaultMaxFrameLength caps one RSocket frame before TCP length prefix bytes.
	DefaultMaxFrameLength = 1 << 20
	// DefaultMaxReassemblyBytes caps one reassembled logical message.
	DefaultMaxReassemblyBytes = 2 << 20
	// DefaultMaxFragments caps fragments in one logical sequence.
	DefaultMaxFragments = 2048
)

// Config configures a connection decoder/session. Zero values select defaults.
type Config struct {
	// MaxMemory bounds retained decoder input and is used as the default budget
	// for derived frame and reassembly limits.
	MaxMemory int
	// MaxFrameLength bounds the 24-bit RSocket frame length (excluding the
	// three-byte TCP prefix).
	MaxFrameLength int
	// MaxReassembledBytes bounds one reassembled fragmented message.
	MaxReassembledBytes int
	// MaxFragments bounds the number of fragments in one sequence.
	MaxFragments int
}

// DefaultConfig returns the production-safe default configuration.
func DefaultConfig() Config {
	return Config{
		MaxMemory:           DefaultMaxMemory,
		MaxFrameLength:      DefaultMaxFrameLength,
		MaxReassembledBytes: DefaultMaxReassemblyBytes,
		MaxFragments:        DefaultMaxFragments,
	}
}

func (c Config) normalize() Config {
	if c.MaxMemory <= 0 {
		c.MaxMemory = DefaultMaxMemory
	}
	if minimum := LengthPrefixSize + HeaderSize; c.MaxMemory < minimum {
		c.MaxMemory = minimum
	}
	if c.MaxFrameLength <= 0 {
		c.MaxFrameLength = DefaultMaxFrameLength
	}
	if c.MaxFrameLength > MaxWireFrameLength {
		c.MaxFrameLength = MaxWireFrameLength
	}
	if limit := c.MaxMemory - LengthPrefixSize; c.MaxFrameLength > limit {
		c.MaxFrameLength = limit
	}
	if c.MaxReassembledBytes <= 0 {
		c.MaxReassembledBytes = DefaultMaxReassemblyBytes
	}
	if c.MaxReassembledBytes > c.MaxMemory {
		c.MaxReassembledBytes = c.MaxMemory
	}
	if c.MaxFragments <= 0 {
		c.MaxFragments = DefaultMaxFragments
	}
	if c.MaxFragments > 1_000_000 {
		c.MaxFragments = 1_000_000
	}
	return c
}

// ReassemblyConfig configures fragment reassembly.
type ReassemblyConfig struct {
	MaxMessageBytes int
	MaxFragments    int
}

// DefaultReassemblyConfig returns the default reassembly limits.
func DefaultReassemblyConfig() ReassemblyConfig {
	return ReassemblyConfig{
		MaxMessageBytes: DefaultMaxReassemblyBytes,
		MaxFragments:    DefaultMaxFragments,
	}
}

func (c ReassemblyConfig) normalize() ReassemblyConfig {
	if c.MaxMessageBytes <= 0 {
		c.MaxMessageBytes = DefaultMaxReassemblyBytes
	}
	if c.MaxMessageBytes > DefaultMaxMemory {
		c.MaxMessageBytes = DefaultMaxMemory
	}
	if c.MaxFragments <= 0 {
		c.MaxFragments = DefaultMaxFragments
	}
	if c.MaxFragments > 1_000_000 {
		c.MaxFragments = 1_000_000
	}
	return c
}
