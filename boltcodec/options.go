package boltcodec

type Option func(*config)

type config struct {
	maxFrameSize int
}

func defaultConfig() config {
	return config{maxFrameSize: DefaultMaxFrameSize}
}

// WithMaxFrameSize sets the maximum accepted encoded frame size in bytes.
// Values must be positive and cannot exceed MaximumFrameSize.
func WithMaxFrameSize(maxFrameSize int) Option {
	return func(c *config) {
		c.maxFrameSize = maxFrameSize
	}
}

func applyOptions(opts ...Option) (config, error) {
	c := defaultConfig()
	for _, opt := range opts {
		opt(&c)
	}
	if c.maxFrameSize <= 0 || c.maxFrameSize > MaximumFrameSize {
		return config{}, ErrInvalidConfiguration
	}
	return c, nil
}
