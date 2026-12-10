package ptpv2

import "fmt"

// Option configures a decoder or one-shot decode call.
type Option func(*config)

type config struct {
	maxMemory            int
	maxFrameSize         int
	allowedMinorVersions map[uint8]struct{}
	allowedDomains       map[uint8]struct{}
	allowedTransport     map[uint8]struct{}
	requireEvenTLV       bool
}

func defaultConfig() config {
	return config{
		maxMemory:            DefaultMaxMemory,
		maxFrameSize:         MaxWireLength,
		allowedMinorVersions: map[uint8]struct{}{MinorVersion2008: {}, MinorVersion2019: {}},
		allowedDomains:       nil,
		allowedTransport:     nil,
		requireEvenTLV:       true,
	}
}

var defaultConfigInstance = defaultConfig()

func applyOptions(options []Option) (config, error) {
	cfg := defaultConfigInstance
	for _, option := range options {
		if option != nil {
			option(&cfg)
		}
	}
	if err := cfg.validate(); err != nil {
		return config{}, err
	}
	return cfg, nil
}

func (c config) validate() error {
	if c.maxMemory < HeaderSize {
		return parseError(KindInvalidOption, 0, ErrInvalidOption,
			fmt.Sprintf("MaxMemory must be at least %d bytes, got %d", HeaderSize, c.maxMemory))
	}
	if c.maxFrameSize < HeaderSize {
		return parseError(KindInvalidOption, 0, ErrInvalidOption,
			fmt.Sprintf("MaxFrameSize must be at least %d bytes, got %d", HeaderSize, c.maxFrameSize))
	}
	if c.maxFrameSize > MaxWireLength {
		return parseError(KindInvalidOption, 0, ErrInvalidOption,
			fmt.Sprintf("MaxFrameSize cannot exceed %d because messageLength is uint16", MaxWireLength))
	}
	if c.maxMemory < c.maxFrameSize {
		return parseError(KindInvalidOption, 0, ErrInvalidOption,
			fmt.Sprintf("MaxMemory (%d) must be at least MaxFrameSize (%d)", c.maxMemory, c.maxFrameSize))
	}
	return nil
}

func valueAllowed(allowed map[uint8]struct{}, value uint8) bool {
	if allowed == nil {
		return true
	}
	_, ok := allowed[value]
	return ok
}

// WithMaxMemory bounds retained stream bytes and decoder scratch in bytes.
// The default is DefaultMaxMemory (4 MiB).
func WithMaxMemory(bytes int) Option {
	return func(cfg *config) {
		cfg.maxMemory = bytes
	}
}

// WithMaxFrameSize limits the declared PTP message length. It defaults to the
// uint16 wire maximum of 65535 octets.
func WithMaxFrameSize(bytes int) Option {
	return func(cfg *config) {
		cfg.maxFrameSize = bytes
	}
}

// WithAllowedDomains restricts accepted domainNumber values. When unused,
// every syntactically valid uint8 domain is accepted.
func WithAllowedDomains(domains ...uint8) Option {
	return func(cfg *config) {
		cfg.allowedDomains = make(map[uint8]struct{}, len(domains))
		for _, domain := range domains {
			cfg.allowedDomains[domain] = struct{}{}
		}
	}
}

// WithAllowAllDomains removes a domain policy restriction.
func WithAllowAllDomains() Option {
	return func(cfg *config) {
		cfg.allowedDomains = nil
	}
}

// WithAllowedTransportSpecific restricts the four-bit transportSpecific field.
// When unused, all four-bit values are accepted.
func WithAllowedTransportSpecific(values ...uint8) Option {
	return func(cfg *config) {
		cfg.allowedTransport = make(map[uint8]struct{}, len(values))
		for _, value := range values {
			cfg.allowedTransport[value&0x0F] = struct{}{}
		}
	}
}

// WithAllowedMinorVersions restricts the PTP minor version nibble. The
// default accepts 0 (IEEE 1588-2008) and 1 (IEEE 1588-2019/PTPv2.1).
func WithAllowedMinorVersions(minorVersions ...uint8) Option {
	return func(cfg *config) {
		cfg.allowedMinorVersions = make(map[uint8]struct{}, len(minorVersions))
		for _, minor := range minorVersions {
			cfg.allowedMinorVersions[minor&0x0F] = struct{}{}
		}
	}
}

// WithAcceptAnyMinorVersion accepts any four-bit minor/resident nibble while
// still requiring versionPTP major value 2.
func WithAcceptAnyMinorVersion() Option {
	return func(cfg *config) {
		cfg.allowedMinorVersions = nil
	}
}

// WithOddTLVAllowed disables the audit profile's even-length TLV validation.
// The default rejects TLV length fields whose value length is odd.
func WithOddTLVAllowed() Option {
	return func(cfg *config) {
		cfg.requireEvenTLV = false
	}
}
