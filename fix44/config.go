package fix44

const (
	// SOH is the FIX field delimiter (0x01).
	SOH byte = 0x01

	// BeginStringFIX44 is the standard FIX 4.4 BeginString value.
	BeginStringFIX44 = "FIX.4.4"

	// BeginPrefix is the canonical opening of a FIX 4.4 frame, including SOH.
	BeginPrefix = "8=FIX.4.4\x01"

	defaultMaxBodyLength = 16 << 20
)

type config struct {
	requireBeginString bool
	allowedBegin       map[string]struct{}
	validateChecksum   bool
	maxBodyLength      int
	recover            bool
}

func defaultConfig() config {
	return config{
		requireBeginString: true,
		allowedBegin: map[string]struct{}{
			BeginStringFIX44: {},
		},
		validateChecksum: true,
		maxBodyLength:    defaultMaxBodyLength,
		recover:          true,
	}
}

// Option configures decoding and stream reassembly.
type Option func(*config)

// WithAllowMissingBeginString accepts frames that start directly with tag 9.
// Strict Decode otherwise requires the canonical 8=FIX.4.4 SOH prefix.
func WithAllowMissingBeginString() Option {
	return func(c *config) {
		c.requireBeginString = false
	}
}

// WithBeginString adds an accepted BeginString value. The canonical FIX 4.4
// value remains accepted unless the option is used to construct a fresh config.
func WithBeginString(value string) Option {
	return func(c *config) {
		if c.allowedBegin == nil {
			c.allowedBegin = make(map[string]struct{})
		}
		c.allowedBegin[value] = struct{}{}
		c.requireBeginString = true
	}
}

// WithChecksumValidation toggles tag 10 verification. Validation is enabled
// by default; disabling it is intended for diagnostics and controlled tests.
func WithChecksumValidation(enabled bool) Option {
	return func(c *config) {
		c.validateChecksum = enabled
	}
}

// WithMaxBodyLength bounds the value declared by tag 9 and the bytes consumed
// for a length-delimited binary field. A non-positive value is ignored.
func WithMaxBodyLength(bytes int) Option {
	return func(c *config) {
		if bytes > 0 {
			c.maxBodyLength = bytes
		}
	}
}

// WithRecovery controls whether StreamDecoder skips a rejected candidate and
// resynchronizes at the next BeginPrefix. Recovery is enabled by default.
func WithRecovery(enabled bool) Option {
	return func(c *config) {
		c.recover = enabled
	}
}
