package rfb

// Default limits. They are deliberately generous for audit workloads while
// keeping every allocation path bounded by an int on 32-bit platforms.
const (
	defaultMaxBuffered              = 32 << 20 // 32 MiB of retained wire bytes
	defaultMaxRectangles            = 65535
	defaultMaxSubrects              = 65535
	defaultMaxColourMapEntries      = 65535
	defaultMaxRRESize               = 16 << 20
	defaultMaxZRLECompressed        = 4 << 20
	defaultMaxDecompressed          = 64 << 20
	defaultMaxBytesPerPixel         = 4
	maxWire16                  uint = 65535
	maxColourMapIndex          uint = 65536
)

// Config carries the negotiated session parameters and the hard memory/count
// limits. The zero value is not valid; use DefaultConfig and override fields.
// A zero limit field is replaced by its default when a decoder/encoder is
// constructed.
type Config struct {
	// ViewportW/ViewportH are the negotiated framebuffer dimensions. When both
	// are zero the viewport check is disabled and only the 16-bit arithmetic
	// checks remain. Set them to enforce containment.
	ViewportW uint16
	ViewportH uint16

	// BytesPerPixel is the negotiated pixel size (1..4). ZRLE derives its
	// compact pixel size as min(BytesPerPixel, 3).
	BytesPerPixel int

	// MaxBuffered is the maximum number of undecoded wire bytes the decoder
	// retains across Feed calls. Appending a chunk that would exceed it fails.
	MaxBuffered uint64

	// MaxRectangles caps the rectangle count in one FramebufferUpdate.
	MaxRectangles int

	// MaxSubrects caps the sub-rectangle count of one RRE rectangle and the
	// cumulative validated sub-rectangle count of Hextile/ZRLE tiles.
	MaxSubrects int

	// MaxColourMapEntries caps the entry count of SetColourMapEntries.
	MaxColourMapEntries int

	// MaxRRESize caps the total encoded size of one RRE rectangle.
	MaxRRESize uint64

	// MaxZRLECompressed caps the carrier length of one ZRLE rectangle.
	MaxZRLECompressed uint64

	// MaxDecompressed caps the inflated byte count of one ZRLE rectangle.
	MaxDecompressed uint64

	// CapturePayloads makes the decoder retain Raw pixel payloads and inflated
	// ZRLE tile streams on the emitted events. Retained copies still count
	// against the relevant limits. It is off by default to minimize memory.
	CapturePayloads bool
}

// DefaultConfig returns a config suitable for typical 32bpp sessions with no
// fixed viewport.
func DefaultConfig() Config {
	return Config{
		BytesPerPixel:       defaultMaxBytesPerPixel,
		MaxBuffered:         defaultMaxBuffered,
		MaxRectangles:       defaultMaxRectangles,
		MaxSubrects:         defaultMaxSubrects,
		MaxColourMapEntries: defaultMaxColourMapEntries,
		MaxRRESize:          defaultMaxRRESize,
		MaxZRLECompressed:   defaultMaxZRLECompressed,
		MaxDecompressed:     defaultMaxDecompressed,
	}
}

func normalizeConfig(c *Config) error {
	if c.BytesPerPixel <= 0 {
		c.BytesPerPixel = defaultMaxBytesPerPixel
	}
	if c.BytesPerPixel > defaultMaxBytesPerPixel {
		return wrap(ErrInvalidConfig, "BytesPerPixel must be 1..4")
	}
	if c.MaxBuffered == 0 {
		c.MaxBuffered = defaultMaxBuffered
	}
	if c.MaxRectangles == 0 {
		c.MaxRectangles = defaultMaxRectangles
	}
	if c.MaxSubrects == 0 {
		c.MaxSubrects = defaultMaxSubrects
	}
	if c.MaxColourMapEntries == 0 {
		c.MaxColourMapEntries = defaultMaxColourMapEntries
	}
	if c.MaxRRESize == 0 {
		c.MaxRRESize = defaultMaxRRESize
	}
	if c.MaxZRLECompressed == 0 {
		c.MaxZRLECompressed = defaultMaxZRLECompressed
	}
	if c.MaxDecompressed == 0 {
		c.MaxDecompressed = defaultMaxDecompressed
	}
	if c.MaxRRESize > c.MaxBuffered || c.MaxZRLECompressed > c.MaxBuffered {
		return wrap(ErrInvalidConfig, "sub-stream caps must not exceed MaxBuffered")
	}
	if c.MaxDecompressed < c.MaxZRLECompressed {
		return wrap(ErrInvalidConfig, "MaxDecompressed must be >= MaxZRLECompressed")
	}
	return nil
}

// mulChecked returns a*b and false when the multiplication overflows uint64.
func mulChecked(a, b uint64) (uint64, bool) {
	if a == 0 || b == 0 {
		return 0, true
	}
	if b > (^uint64(0))/a {
		return 0, false
	}
	return a * b, true
}

// checkGeometry enforces the 16-bit wire range first and viewport containment
// second. All additions stay in uint32, so a malicious pair can never wrap.
func checkGeometry(cfg Config, x, y, w, h uint16) error {
	const mask16 = uint32(65535)
	if uint32(x)+uint32(w) > mask16 || uint32(y)+uint32(h) > mask16 {
		return wrap(ErrGeometryOverflow, "16-bit coordinate sum overflow")
	}
	if cfg.ViewportW != 0 || cfg.ViewportH != 0 {
		if uint32(x)+uint32(w) > uint32(cfg.ViewportW) ||
			uint32(y)+uint32(h) > uint32(cfg.ViewportH) {
			return wrap(ErrOutsideViewport, "rectangle exceeds framebuffer viewport")
		}
	}
	return nil
}
