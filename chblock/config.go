package chblock

import (
	"fmt"
)

// Format selects the wire dialect understood by a decoder.
type Format string

const (
	// FormatNative is ClickHouse Native column blocks without the TCP BlockInfo prefix,
	// as used by HTTP FORMAT Native and byte-stream fixtures.
	FormatNative Format = "native"
	// FormatNativeTCP includes the Native BlockInfo prefix used by the native TCP path.
	FormatNativeTCP Format = "native-tcp"
	// FormatRowBinary is row-oriented RowBinary without names and types.
	FormatRowBinary Format = "rowbinary"
	// FormatRowBinaryWithNamesAndTypes is RowBinary with its name/type header.
	FormatRowBinaryWithNamesAndTypes Format = "rowbinary-with-names-and-types"
)

// LCDialect selects the LowCardinality wire layout.
type LCDialect int

const (
	// LCDialectCurrent uses version UInt64, IndexesSerializationType UInt64 bitfield,
	// dictionary count UInt64, keys, index row count UInt64 and indexes.
	LCDialectCurrent LCDialect = iota
	// LCDialectLegacy uses version UInt64, index row count VarUInt, index width byte,
	// indexes, dictionary count VarUInt and dictionary keys.
	LCDialectLegacy
)

const (
	defaultMemoryBudget     int64  = 64 << 20
	defaultMaxRows          uint64 = 1_000_000
	defaultMaxColumns       uint64 = 4096
	defaultMaxNameLength           = 1024
	defaultMaxTypeLength           = 4096
	defaultMaxStringBytes   int64  = 16 << 20
	defaultMaxDictionary    uint64 = 1_000_000
	defaultMaxArrayElements uint64 = 10_000_000
	defaultMaxNestingDepth         = 32
	defaultReaderBufferSize        = 4096
	defaultMaxInfoFields           = 32
)

// Config contains all safety limits for one block. Values are copied and never
// mutated by a decoder.
type Config struct {
	// MemoryBudget is the maximum live decoded model and parser scratch charged
	// to one block, in bytes. Zero means DefaultConfig's 64 MiB budget.
	MemoryBudget int64

	// MaxBlockBytes is a deprecated alias for MemoryBudget. When MemoryBudget
	// is zero it is used during normalization.
	MaxBlockBytes int64

	// MaxRows caps the declared Native row count and the number of RowBinary rows.
	MaxRows uint64
	// MaxColumns caps the number of columns in a Native or names/types header.
	MaxColumns uint64
	// MaxBlockInfoFields caps BlockInfo field records in one prefix.
	MaxBlockInfoFields int

	// MaxNameLength caps a column name byte length.
	MaxNameLength int
	// MaxTypeLength caps a ClickHouse type expression byte length.
	MaxTypeLength int
	// MaxStringBytes caps one String/FixedString/key byte payload.
	MaxStringBytes int64

	// MaxDictionarySize caps LowCardinality dictionary entry counts.
	MaxDictionarySize uint64
	// MaxArrayElements caps cumulative elements in one Native array column and
	// one RowBinary array value.
	MaxArrayElements uint64
	// MaxNestingDepth caps recursive type/array nesting.
	MaxNestingDepth int

	// ReaderBufferSize is the reusable streaming read buffer charged to the block.
	ReaderBufferSize int

	// LCDialect selects the LowCardinality encoding variant.
	LCDialect LCDialect

	// CustomSerializationHeader enables the per-column custom serialization byte.
	CustomSerializationHeader bool

	// StrictCanonicalVarUInt rejects non-minimal VarUInt encodings. The default
	// remains permissive about canonical length while still rejecting >10 bytes
	// and uint64 shift overflow.
	StrictCanonicalVarUInt bool
}

// Options is an alias for Config for callers that prefer the name Options.
type Options = Config

// Option mutates a Config before normalization.
type Option func(*Config)

// DefaultConfig returns conservative gateway limits.
func DefaultConfig() Config {
	return Config{
		MemoryBudget:       defaultMemoryBudget,
		MaxBlockBytes:      defaultMemoryBudget,
		MaxRows:            defaultMaxRows,
		MaxColumns:         defaultMaxColumns,
		MaxBlockInfoFields: defaultMaxInfoFields,
		MaxNameLength:      defaultMaxNameLength,
		MaxTypeLength:      defaultMaxTypeLength,
		MaxStringBytes:     defaultMaxStringBytes,
		MaxDictionarySize:  defaultMaxDictionary,
		MaxArrayElements:   defaultMaxArrayElements,
		MaxNestingDepth:    defaultMaxNestingDepth,
		ReaderBufferSize:   defaultReaderBufferSize,
		LCDialect:          LCDialectCurrent,
	}
}

// WithMemoryBudget sets the per-block live memory budget in bytes.
func WithMemoryBudget(bytes int64) Option {
	return func(c *Config) {
		c.MemoryBudget = bytes
		c.MaxBlockBytes = bytes
	}
}

// WithMaxRows sets the maximum number of rows in one block.
func WithMaxRows(rows uint64) Option {
	return func(c *Config) { c.MaxRows = rows }
}

// WithMaxColumns sets the maximum number of columns in one block.
func WithMaxColumns(columns uint64) Option {
	return func(c *Config) { c.MaxColumns = columns }
}

// WithMaxNameLength sets the maximum column name byte length.
func WithMaxNameLength(length int) Option {
	return func(c *Config) { c.MaxNameLength = length }
}

// WithMaxTypeLength sets the maximum type expression byte length.
func WithMaxTypeLength(length int) Option {
	return func(c *Config) { c.MaxTypeLength = length }
}

// WithMaxStringBytes sets the maximum individual string payload size.
func WithMaxStringBytes(bytes int64) Option {
	return func(c *Config) { c.MaxStringBytes = bytes }
}

// WithMaxDictionarySize sets the maximum LowCardinality dictionary size.
func WithMaxDictionarySize(size uint64) Option {
	return func(c *Config) { c.MaxDictionarySize = size }
}

// WithMaxArrayElements sets the maximum array element count.
func WithMaxArrayElements(count uint64) Option {
	return func(c *Config) { c.MaxArrayElements = count }
}

// WithMaxNestingDepth sets the maximum recursive type depth.
func WithMaxNestingDepth(depth int) Option {
	return func(c *Config) { c.MaxNestingDepth = depth }
}

// WithReaderBufferSize sets the streaming reader buffer size.
func WithReaderBufferSize(size int) Option {
	return func(c *Config) { c.ReaderBufferSize = size }
}

// WithLCDialect selects a LowCardinality wire dialect.
func WithLCDialect(dialect LCDialect) Option {
	return func(c *Config) { c.LCDialect = dialect }
}

// WithCustomSerializationHeader enables parsing the native per-column
// custom-serialization presence byte.
func WithCustomSerializationHeader() Option {
	return func(c *Config) { c.CustomSerializationHeader = true }
}

// WithStrictCanonicalVarUInt enables rejection of non-minimal VarUInt bytes.
func WithStrictCanonicalVarUInt() Option {
	return func(c *Config) { c.StrictCanonicalVarUInt = true }
}

// Normalize fills zero values with defaults and validates the resulting limits.
func (c Config) Normalize() (Config, error) {
	if c.MemoryBudget < 0 || c.MaxBlockBytes < 0 {
		return c, &ProtocolError{Code: CodeInvalidConfig, Err: ErrInvalidConfig, Message: "memory budget cannot be negative"}
	}
	if c.MemoryBudget == 0 {
		if c.MaxBlockBytes > 0 {
			c.MemoryBudget = c.MaxBlockBytes
		} else {
			c.MemoryBudget = defaultMemoryBudget
		}
	}
	if c.MaxBlockBytes == 0 {
		c.MaxBlockBytes = c.MemoryBudget
	}
	if c.MaxRows == 0 {
		c.MaxRows = defaultMaxRows
	}
	if c.MaxColumns == 0 {
		c.MaxColumns = defaultMaxColumns
	}
	if c.MaxBlockInfoFields <= 0 {
		c.MaxBlockInfoFields = defaultMaxInfoFields
	}
	if c.MaxNameLength <= 0 {
		c.MaxNameLength = defaultMaxNameLength
	}
	if c.MaxTypeLength <= 0 {
		c.MaxTypeLength = defaultMaxTypeLength
	}
	if c.MaxStringBytes <= 0 {
		c.MaxStringBytes = defaultMaxStringBytes
	}
	if c.MaxDictionarySize == 0 {
		c.MaxDictionarySize = defaultMaxDictionary
	}
	if c.MaxArrayElements == 0 {
		c.MaxArrayElements = defaultMaxArrayElements
	}
	if c.MaxNestingDepth <= 0 {
		c.MaxNestingDepth = defaultMaxNestingDepth
	}
	if c.ReaderBufferSize <= 0 {
		c.ReaderBufferSize = defaultReaderBufferSize
	}
	if c.LCDialect < LCDialectCurrent || c.LCDialect > LCDialectLegacy {
		return c, &ProtocolError{Code: CodeInvalidConfig, Err: ErrInvalidConfig, Message: fmt.Sprintf("unknown LowCardinality dialect %d", c.LCDialect)}
	}
	if c.MemoryBudget < int64(c.ReaderBufferSize) {
		return c, &ProtocolError{Code: CodeInvalidConfig, Err: ErrInvalidConfig, Message: "MemoryBudget must be at least ReaderBufferSize"}
	}
	return c, nil
}

func resolveConfig(opts []Option) (Config, error) {
	cfg := DefaultConfig()
	for _, opt := range opts {
		if opt != nil {
			opt(&cfg)
		}
	}
	return cfg.Normalize()
}

func configOr(cfg Config, opts []Option) (Config, error) {
	if len(opts) == 0 {
		return cfg.Normalize()
	}
	return resolveConfig(opts)
}
