package eviction

import (
	"fmt"
	"time"
)

// Config is the eviction manager configuration. All maps are keyed by the
// canonical signal names (see Signal constants).
type Config struct {
	// HardThresholds are immediate eviction thresholds. A signal breaches a
	// hard threshold as soon as Available < Resolve(threshold, capacity).
	HardThresholds map[Signal]Threshold
	// SoftThresholds are delayed eviction thresholds. A soft breach only
	// activates after the signal stays below the threshold for
	// SoftGracePeriods[signal] continuously.
	SoftThresholds map[Signal]Threshold
	// SoftGracePeriods is the continuous duration a soft threshold must be
	// breached before it activates. Every configured soft threshold requires
	// an entry.
	SoftGracePeriods map[Signal]time.Duration
	// MinimumReclaim is the extra amount that must be reclaimed before a
	// pressure condition is allowed to clear. The recovery water mark for a
	// signal is threshold + MinimumReclaim.
	MinimumReclaim map[Signal]Threshold
	// PressureTransitionPeriod is how long a signal must remain at/above the
	// recovery water mark before the corresponding node condition flips from
	// True back to False. A value of zero clears the condition as soon as the
	// water mark is reached.
	PressureTransitionPeriod time.Duration
	// MonitoringInterval is the suggested sampling interval for a runtime
	// driver loop. The decision engine itself is pull-based and does not use
	// it.
	MonitoringInterval time.Duration
	// MaxPodGracePeriodSeconds caps the termination grace period used for soft
	// evictions: grace = min(pod.TerminationGracePeriodSeconds,
	// MaxPodGracePeriodSeconds). A value of zero means no cap, matching the
	// Kubelet default where evictionMaxPodGracePeriod=0 leaves the pod's own
	// grace period in effect. Hard evictions always use gracePeriod=0.
	MaxPodGracePeriodSeconds int64
}

// DefaultConfig returns a Config populated with the upstream Kubelet default
// hard eviction thresholds and transition timings. Soft thresholds are left
// empty because Kubelet ships no soft defaults.
func DefaultConfig() Config {
	return Config{
		HardThresholds: map[Signal]Threshold{
			SignalMemoryAvailable:  MustParseThreshold("100Mi"),
			SignalNodeFSAvailable:  MustParseThreshold("10%"),
			SignalNodeFSInodesFree: MustParseThreshold("5%"),
			SignalImageFSAvailable: MustParseThreshold("15%"),
			SignalPIDAvailable:     MustParseThreshold("100"),
		},
		SoftThresholds:           map[Signal]Threshold{},
		SoftGracePeriods:         map[Signal]time.Duration{},
		MinimumReclaim:           map[Signal]Threshold{},
		PressureTransitionPeriod: 5 * time.Minute,
		MonitoringInterval:       10 * time.Second,
		MaxPodGracePeriodSeconds: 0,
	}
}

// Clone returns a deep copy of the configuration (maps are copied).
func (c Config) Clone() Config {
	clone := c
	clone.HardThresholds = cloneThresholdMap(c.HardThresholds)
	clone.SoftThresholds = cloneThresholdMap(c.SoftThresholds)
	clone.MinimumReclaim = cloneThresholdMap(c.MinimumReclaim)
	clone.SoftGracePeriods = make(map[Signal]time.Duration, len(c.SoftGracePeriods))
	for signal, period := range c.SoftGracePeriods {
		clone.SoftGracePeriods[signal] = period
	}
	return clone
}

func cloneThresholdMap(in map[Signal]Threshold) map[Signal]Threshold {
	out := make(map[Signal]Threshold, len(in))
	for signal, threshold := range in {
		out[signal] = threshold
	}
	return out
}

// Validate checks the configuration for the invariants required by the state
// machine and planner.
func (c Config) Validate() error {
	for signal, threshold := range c.HardThresholds {
		if !signal.Valid() {
			return fmt.Errorf("eviction: invalid hard threshold signal %q", signal)
		}
		if threshold.String() == "" {
			return fmt.Errorf("eviction: empty hard threshold for %s", signal)
		}
	}
	for signal, threshold := range c.SoftThresholds {
		if !signal.Valid() {
			return fmt.Errorf("eviction: invalid soft threshold signal %q", signal)
		}
		if threshold.String() == "" {
			return fmt.Errorf("eviction: empty soft threshold for %s", signal)
		}
		grace, ok := c.SoftGracePeriods[signal]
		if !ok {
			return fmt.Errorf("eviction: soft threshold for %s requires evictionSoftGracePeriod", signal)
		}
		if grace < 0 {
			return fmt.Errorf("eviction: soft grace period for %s must be non-negative, got %s", signal, grace)
		}
	}
	for signal, grace := range c.SoftGracePeriods {
		if _, ok := c.SoftThresholds[signal]; !ok {
			return fmt.Errorf("eviction: soft grace period for %s requires a matching soft threshold", signal)
		}
		if !signal.Valid() {
			return fmt.Errorf("eviction: invalid soft grace signal %q", signal)
		}
		_ = grace
	}
	for signal, threshold := range c.MinimumReclaim {
		if !signal.Valid() {
			return fmt.Errorf("eviction: invalid minimum reclaim signal %q", signal)
		}
		if threshold.String() == "" {
			return fmt.Errorf("eviction: empty minimum reclaim for %s", signal)
		}
	}
	if c.PressureTransitionPeriod < 0 {
		return fmt.Errorf("eviction: pressure transition period must be non-negative, got %s", c.PressureTransitionPeriod)
	}
	if c.MonitoringInterval < 0 {
		return fmt.Errorf("eviction: monitoring interval must be non-negative, got %s", c.MonitoringInterval)
	}
	if c.MaxPodGracePeriodSeconds < 0 {
		return fmt.Errorf("eviction: max pod grace period must be non-negative seconds, got %d", c.MaxPodGracePeriodSeconds)
	}
	return nil
}

// ConfigSpec is the stringly-typed configuration shape typically loaded from
// a Kubelet-style config file or flags. Duration fields use Go duration
// syntax ("30s", "1m30s", "5m").
type ConfigSpec struct {
	// HardThresholds maps signal name to threshold spelling, e.g.
	// {"memory.available": "500Mi", "nodefs.available": "10%"}.
	HardThresholds map[string]string
	// SoftThresholds maps signal name to threshold spelling.
	SoftThresholds map[string]string
	// SoftGracePeriods maps signal name to a Go duration string.
	SoftGracePeriods map[string]string
	// MinimumReclaim maps signal name to a reclaim amount, e.g.
	// {"memory.available": "500Mi"}. Percentages are accepted as well.
	MinimumReclaim map[string]string
	// PressureTransitionPeriod is a Go duration string ("5m"). Empty uses the
	// DefaultConfig value.
	PressureTransitionPeriod string
	// MonitoringInterval is a Go duration string ("10s").
	MonitoringInterval string
	// MaxPodGracePeriodSeconds caps soft-eviction pod grace periods; zero
	// means no cap.
	MaxPodGracePeriodSeconds int64
}

// ParseConfig parses a ConfigSpec into a validated Config. Empty maps fall
// back to the DefaultConfig hard thresholds when UseDefaults is true; when
// UseDefaults is false the corresponding maps start empty.
func ParseConfig(spec ConfigSpec, useDefaults bool) (Config, error) {
	var cfg Config
	if useDefaults {
		cfg = DefaultConfig()
	} else {
		cfg = Config{
			HardThresholds:           map[Signal]Threshold{},
			SoftThresholds:           map[Signal]Threshold{},
			SoftGracePeriods:         map[Signal]time.Duration{},
			MinimumReclaim:           map[Signal]Threshold{},
			PressureTransitionPeriod: 5 * time.Minute,
			MonitoringInterval:       10 * time.Second,
		}
	}

	if len(spec.HardThresholds) > 0 {
		cfg.HardThresholds = map[Signal]Threshold{}
		for name, raw := range spec.HardThresholds {
			signal, err := validateSignalName(name)
			if err != nil {
				return Config{}, err
			}
			threshold, err := ParseThreshold(raw)
			if err != nil {
				return Config{}, err
			}
			cfg.HardThresholds[signal] = threshold
		}
	}
	if len(spec.SoftThresholds) > 0 {
		cfg.SoftThresholds = map[Signal]Threshold{}
		for name, raw := range spec.SoftThresholds {
			signal, err := validateSignalName(name)
			if err != nil {
				return Config{}, err
			}
			threshold, err := ParseThreshold(raw)
			if err != nil {
				return Config{}, err
			}
			cfg.SoftThresholds[signal] = threshold
		}
	}
	if len(spec.SoftGracePeriods) > 0 {
		cfg.SoftGracePeriods = map[Signal]time.Duration{}
		for name, raw := range spec.SoftGracePeriods {
			signal, err := validateSignalName(name)
			if err != nil {
				return Config{}, err
			}
			period, err := time.ParseDuration(raw)
			if err != nil {
				return Config{}, fmt.Errorf("eviction: invalid soft grace period for %s: %w", name, err)
			}
			cfg.SoftGracePeriods[signal] = period
		}
	}
	if len(spec.MinimumReclaim) > 0 {
		cfg.MinimumReclaim = map[Signal]Threshold{}
		for name, raw := range spec.MinimumReclaim {
			signal, err := validateSignalName(name)
			if err != nil {
				return Config{}, err
			}
			threshold, err := ParseThreshold(raw)
			if err != nil {
				return Config{}, err
			}
			cfg.MinimumReclaim[signal] = threshold
		}
	}
	if spec.PressureTransitionPeriod != "" {
		period, err := time.ParseDuration(spec.PressureTransitionPeriod)
		if err != nil {
			return Config{}, fmt.Errorf("eviction: invalid pressure transition period: %w", err)
		}
		cfg.PressureTransitionPeriod = period
	}
	if spec.MonitoringInterval != "" {
		period, err := time.ParseDuration(spec.MonitoringInterval)
		if err != nil {
			return Config{}, fmt.Errorf("eviction: invalid monitoring interval: %w", err)
		}
		cfg.MonitoringInterval = period
	}
	cfg.MaxPodGracePeriodSeconds = spec.MaxPodGracePeriodSeconds
	if err := cfg.Validate(); err != nil {
		return Config{}, err
	}
	return cfg, nil
}
