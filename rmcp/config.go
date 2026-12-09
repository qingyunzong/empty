package rmcp

// Config controls strictness and session-profile-dependent validation. The
// zero value is not usable; use DefaultConfig and the Option helpers.
type Config struct {
	// IntegrityTagLength is the negotiated Integrity Data (MAC/truncated
	// digest) length in bytes. Positive values pin trailer placement. When
	// zero and AutoDetectIntegrityTag is true, Parse tries the standard IPMI
	// tag lengths and accepts the unique closure that also matches the
	// Next Header and pad-fill invariants.
	IntegrityTagLength int
	// AutoDetectIntegrityTag enables standard tag-length probing.
	AutoDetectIntegrityTag bool

	// ConfidentialityBlockSize is the block size (16 for AES-CBC-128) used to
	// verify that the encrypted region length is a whole number of blocks.
	// Zero disables block-alignment checks.
	ConfidentialityBlockSize int

	// ExpectedNextHeader is the required trailer Next Header value.
	ExpectedNextHeader uint8
	// RequireNextHeader enables the Next Header value check.
	RequireNextHeader bool

	// CheckIntegrityPadFill verifies Integrity Pad bytes are 0xFF.
	CheckIntegrityPadFill bool
	// CheckIntegrityAlignment enforces the 4-byte pad closure.
	CheckIntegrityAlignment bool

	// CheckClassReservedBits rejects Message Class bytes with bits 6:5 set.
	CheckClassReservedBits bool
	// CheckRMCPReserved requires RMCP Reserved == 0x00.
	CheckRMCPReserved bool
	// CheckLengthClosure requires declared lengths to match the buffer exactly
	// (RMCP+ Payload Length == datagram length - 16; ASF Data Length closure).
	CheckLengthClosure bool
	// CheckAuthTypeReservedNibble requires the high nibble of the RMCP+
	// AuthType/Format byte to be zero.
	CheckAuthTypeReservedNibble bool
	// CheckASFEnterprise requires ASF Enterprise Number == 4542.
	CheckASFEnterprise bool
	// CheckSetupFlags rejects E/A flags on Open Session/RAKP payload types.
	CheckSetupFlags bool

	// AllowUnknownPayloadType permits 6-bit payload type numbers not in the
	// built-in enum (vendor/OEM extensions). When false they are rejected.
	AllowUnknownPayloadType bool

	// MaxMessageSize bounds the accepted datagram/stream message size.
	MaxMessageSize int
}

// Option mutates a Config.
type Option func(*Config)

// DefaultConfig returns the strict, spec-oriented configuration used by
// ParseDatagram and NewStreamDecoder. It auto-detects the integrity tag
// length and enforces AES block alignment for encrypted regions.
func DefaultConfig() Config {
	return Config{
		IntegrityTagLength:          0,
		AutoDetectIntegrityTag:      true,
		ConfidentialityBlockSize:    AESBlockSize,
		ExpectedNextHeader:          NextHeaderIPMI,
		RequireNextHeader:           true,
		CheckIntegrityPadFill:       true,
		CheckIntegrityAlignment:     true,
		CheckClassReservedBits:      true,
		CheckRMCPReserved:           true,
		CheckLengthClosure:          true,
		CheckAuthTypeReservedNibble: true,
		CheckASFEnterprise:          true,
		CheckSetupFlags:             true,
		AllowUnknownPayloadType:     true,
		MaxMessageSize:              MaxDatagramSize,
	}
}

func applyOptions(cfg *Config, opts []Option) {
	for _, opt := range opts {
		if opt != nil {
			opt(cfg)
		}
	}
}

// WithConfig replaces the configuration with cfg (options applied afterwards
// are still applied on top). It is mainly used internally by StreamDecoder.
func WithConfig(cfg Config) Option {
	return func(dst *Config) { *dst = cfg }
}

// WithIntegrityTagLength pins the Integrity Data length (12 for
// HMAC-SHA1-96/HMAC-SHA256-128, 16 for HMAC-MD5-128). It disables probing.
func WithIntegrityTagLength(n int) Option {
	return func(cfg *Config) {
		cfg.IntegrityTagLength = n
		cfg.AutoDetectIntegrityTag = false
	}
}

// WithAutoIntegrityTag restores standard tag-length probing.
func WithAutoIntegrityTag() Option {
	return func(cfg *Config) {
		cfg.IntegrityTagLength = 0
		cfg.AutoDetectIntegrityTag = true
	}
}

// WithConfidentialityBlockSize sets the expected confidentiality block size
// (16 for AES-CBC-128). Pass 0 to disable alignment enforcement.
func WithConfidentialityBlockSize(blockSize int) Option {
	return func(cfg *Config) { cfg.ConfidentialityBlockSize = blockSize }
}

// WithExpectedNextHeader sets the required trailer Next Header value.
func WithExpectedNextHeader(value byte) Option {
	return func(cfg *Config) {
		cfg.ExpectedNextHeader = value
		cfg.RequireNextHeader = true
	}
}

// WithNextHeaderCheck toggles the Next Header value check.
func WithNextHeaderCheck(enabled bool) Option {
	return func(cfg *Config) { cfg.RequireNextHeader = enabled }
}

// WithIntegrityPadFillCheck toggles the 0xFF pad-byte check.
func WithIntegrityPadFillCheck(enabled bool) Option {
	return func(cfg *Config) { cfg.CheckIntegrityPadFill = enabled }
}

// WithIntegrityAlignmentCheck toggles the 4-byte pad closure check.
func WithIntegrityAlignmentCheck(enabled bool) Option {
	return func(cfg *Config) { cfg.CheckIntegrityAlignment = enabled }
}

// WithLengthClosureCheck toggles exact declared-length closure checks.
func WithLengthClosureCheck(enabled bool) Option {
	return func(cfg *Config) { cfg.CheckLengthClosure = enabled }
}

// WithSetupFlagCheck toggles the Open Session/RAKP E/A flag contradiction check.
func WithSetupFlagCheck(enabled bool) Option {
	return func(cfg *Config) { cfg.CheckSetupFlags = enabled }
}

// WithASFEnterpriseCheck toggles the ASF IANA Enterprise Number check.
func WithASFEnterpriseCheck(enabled bool) Option {
	return func(cfg *Config) { cfg.CheckASFEnterprise = enabled }
}

// WithUnknownPayloadTypes rejects payload type numbers outside the built-in
// IPMI enum when strict is true; vendor payloads are accepted by default.
func WithUnknownPayloadTypes(strict bool) Option {
	return func(cfg *Config) { cfg.AllowUnknownPayloadType = !strict }
}

// WithMaxMessageSize sets the maximum accepted message size in bytes.
func WithMaxMessageSize(n int) Option {
	return func(cfg *Config) { cfg.MaxMessageSize = n }
}

// StrictOptions returns options that reject every reserved/unknown field the
// specification defines, including unknown payload type numbers.
func StrictOptions() []Option {
	return []Option{WithUnknownPayloadTypes(true)}
}

func (cfg Config) validate() error {
	if cfg.MaxMessageSize < FixedHeaderSize {
		return newError(CodeInvalidOption, -1, "MaxMessageSize", "must be at least the fixed header size")
	}
	if cfg.IntegrityTagLength < 0 || cfg.IntegrityTagLength > 256 {
		return newError(CodeInvalidOption, -1, "IntegrityTagLength", "must be in [0,256]")
	}
	if cfg.ConfidentialityBlockSize < 0 || cfg.ConfidentialityBlockSize > 4096 {
		return newError(CodeInvalidOption, -1, "ConfidentialityBlockSize", "must be in [0,4096]")
	}
	return nil
}
