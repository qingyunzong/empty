package drda

import "math"

// Config controls strictness and resource bounds. The zero value is not
// usable directly; use DefaultConfig or NewCodec.
type Config struct {
	// MaxFrameLength bounds the declared DSS LL. The wire field is uint16, so
	// the default is MaxDSSLength and no parser allocation can exceed it.
	MaxFrameLength int

	// MaxObjectLength bounds a decoded DDM span. It defaults to the largest
	// object that can fit inside a maximum-size DSS payload.
	MaxObjectLength int

	// ValidateDDM enables exact DDM LL/CP boundary parsing inside every DSS.
	ValidateDDM bool

	// ValidateChaining enables cross-frame Chained/Continue/correlation rules.
	ValidateChaining bool

	// StrictFormat rejects the reserved 0x80 format bit and unsupported type
	// values that are not in the small known DSS type set.
	StrictFormat bool

	// AllowExtendedLength enables the explicit marker-plus-four-byte-length
	// DDM form in addition to the standard two-byte LL form.
	AllowExtendedLength bool

	// RequireNonZeroCorrelation rejects RC == 0 for request DSS types. Reply
	// and object DSSes may legitimately carry zero in traces and handshakes.
	RequireNonZeroCorrelation bool
}

// Option mutates a Config.
type Option func(*Config)

// DefaultConfig returns the safe interoperable verification configuration.
func DefaultConfig() Config {
	return Config{
		MaxFrameLength:            MaxDSSLength,
		MaxObjectLength:           MaxDSSLength - HeaderSize,
		ValidateDDM:               true,
		ValidateChaining:          true,
		StrictFormat:              false,
		AllowExtendedLength:       true,
		RequireNonZeroCorrelation: false,
	}
}

// WithMaxFrameLength sets an additional defensive DSS size limit.
func WithMaxFrameLength(limit int) Option {
	return func(c *Config) {
		if limit >= MinDSSLength && limit <= MaxDSSLength {
			c.MaxFrameLength = limit
		}
	}
}

// WithMaxObjectLength sets the maximum accepted DDM object span.
func WithMaxObjectLength(limit int) Option {
	return func(c *Config) {
		if limit >= MinDDMObjectLength && limit <= math.MaxInt32 {
			c.MaxObjectLength = limit
		}
	}
}

// WithDDMValidation toggles embedded DDM boundary validation.
func WithDDMValidation(enabled bool) Option {
	return func(c *Config) { c.ValidateDDM = enabled }
}

// WithChainValidation toggles stateful chain/correlation verification.
func WithChainValidation(enabled bool) Option {
	return func(c *Config) { c.ValidateChaining = enabled }
}

// WithStrictFormat rejects reserved and unknown low DSS type values.
func WithStrictFormat(enabled bool) Option {
	return func(c *Config) { c.StrictFormat = enabled }
}

// WithExtendedLength toggles support for the extended DDM length prefix.
func WithExtendedLength(enabled bool) Option {
	return func(c *Config) { c.AllowExtendedLength = enabled }
}

// WithNonZeroRequestCorrelation rejects zero correlation on request DSSes.
func WithNonZeroRequestCorrelation(enabled bool) Option {
	return func(c *Config) { c.RequireNonZeroCorrelation = enabled }
}

func (c Config) normalized() Config {
	if c.MaxFrameLength == 0 {
		c.MaxFrameLength = MaxDSSLength
	}
	if c.MaxObjectLength == 0 {
		c.MaxObjectLength = MaxDSSLength - HeaderSize
	}
	if c.MaxFrameLength < MinDSSLength {
		c.MaxFrameLength = MinDSSLength
	}
	if c.MaxObjectLength < MinDDMObjectLength {
		c.MaxObjectLength = MinDDMObjectLength
	}
	return c
}

func configFromOptions(options []Option) Config {
	cfg := DefaultConfig()
	for _, option := range options {
		if option != nil {
			option(&cfg)
		}
	}
	return cfg.normalized()
}
