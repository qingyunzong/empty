package rdb

const (
	defaultBufferSize       = 32 << 10
	defaultMaxStringBytes   = 192 << 10
	defaultMaxKeyBytes      = 64 << 10
	defaultMaxObjectBytes   = 256 << 10
	defaultMaxCollectionLen = 4 << 10
)

// Default limits used by NewDecoder. They keep one streaming decoder well
// below a 512 KiB peak working set before Go runtime overhead.
const (
	DefaultBufferSize       = defaultBufferSize
	DefaultMaxStringBytes   = defaultMaxStringBytes
	DefaultMaxKeyBytes      = defaultMaxKeyBytes
	DefaultMaxObjectBytes   = defaultMaxObjectBytes
	DefaultMaxCollectionLen = defaultMaxCollectionLen
)

type config struct {
	bufferSize       int
	maxStringBytes   int
	maxKeyBytes      int
	maxObjectBytes   int
	maxCollectionLen uint64
	validateChecksum bool
	strictTrailing   bool
}

func defaultConfig() config {
	return config{
		bufferSize:       defaultBufferSize,
		maxStringBytes:   defaultMaxStringBytes,
		maxKeyBytes:      defaultMaxKeyBytes,
		maxObjectBytes:   defaultMaxObjectBytes,
		maxCollectionLen: defaultMaxCollectionLen,
		validateChecksum: true,
		strictTrailing:   true,
	}
}

// Option configures a Decoder. Options are copied into the decoder; they never
// modify package-global state.
type Option func(*config)

// WithBufferSize sets the decoder's input buffer. The value is clamped to a
// conservative range so a single stream cannot accidentally use an unbounded
// amount of memory.
func WithBufferSize(n int) Option {
	return func(c *config) {
		if n < 512 {
			n = 512
		}
		if n > 256<<10 {
			n = 256 << 10
		}
		c.bufferSize = n
	}
}

// WithMaxStringBytes limits a single decoded string (and the raw payload of a
// compact object) before it is allocated.
func WithMaxStringBytes(n int) Option {
	return func(c *config) {
		if n > 0 {
			c.maxStringBytes = n
		}
	}
}

// WithMaxKeyBytes limits a key before it is allocated.
func WithMaxKeyBytes(n int) Option {
	return func(c *config) {
		if n > 0 {
			c.maxKeyBytes = n
		}
	}
}

// WithMaxObjectBytes limits the total bytes retained by one Entry.
func WithMaxObjectBytes(n int) Option {
	return func(c *config) {
		if n > 0 {
			c.maxObjectBytes = n
		}
	}
}

// WithMaxCollectionEntries limits the number of elements accepted in one
// collection. It is a defence against malicious cardinalities as well as an
// explicit memory bound.
func WithMaxCollectionEntries(n uint64) Option {
	return func(c *config) {
		if n > 0 {
			c.maxCollectionLen = n
		}
	}
}

// WithChecksumValidation enables or disables the trailing CRC64 check. It is
// enabled by default.
func WithChecksumValidation(enabled bool) Option {
	return func(c *config) { c.validateChecksum = enabled }
}

// WithStrictTrailing rejects bytes after the end marker/checksum when the
// input size is known. It is enabled by default.
func WithStrictTrailing(enabled bool) Option {
	return func(c *config) { c.strictTrailing = enabled }
}

// Common aliases using "Size" instead of "Bytes".
func WithMaxStringSize(n int) Option        { return WithMaxStringBytes(n) }
func WithMaxKeySize(n int) Option           { return WithMaxKeyBytes(n) }
func WithMaxObjectSize(n int) Option        { return WithMaxObjectBytes(n) }
func WithMaxCollectionSize(n uint64) Option { return WithMaxCollectionEntries(n) }

// WithoutChecksumValidation disables the trailing CRC64 comparison.
func WithoutChecksumValidation() Option { return WithChecksumValidation(false) }
