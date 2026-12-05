package boundedhash

import (
	"fmt"
	"math"
)

const (
	// DefaultLoadFactor is the c in cap_i = ceil(c * total_load * w_i / sum(w)).
	DefaultLoadFactor = 1.25

	// DefaultVirtualNodesPerWeight gives a weight-one node 128 ring tokens.
	DefaultVirtualNodesPerWeight = 128

	maxVirtualNodesPerNode = 1_000_000
)

// Config controls ring construction and bounded-load admission.
type Config struct {
	// LoadFactor is c and must be strictly greater than 1.
	LoadFactor float64

	// VirtualNodesPerWeight scales the number of ring tokens assigned to a
	// node by its weight. A weight-one node receives this many virtual nodes.
	VirtualNodesPerWeight int

	// TrackKeyMetrics enables per-key active/in-flight counters used by
	// HotKeys and TopKeys.
	TrackKeyMetrics bool
}

// Option mutates a Config while constructing a Router.
type Option func(*Config)

// DefaultConfig returns the production-oriented defaults.
func DefaultConfig() Config {
	return Config{
		LoadFactor:            DefaultLoadFactor,
		VirtualNodesPerWeight: DefaultVirtualNodesPerWeight,
		TrackKeyMetrics:       true,
	}
}

// WithLoadFactor sets the bounded-load balancing factor c.
func WithLoadFactor(factor float64) Option {
	return func(cfg *Config) {
		cfg.LoadFactor = factor
	}
}

// WithVirtualNodesPerWeight sets weighted virtual-node density.
func WithVirtualNodesPerWeight(count int) Option {
	return func(cfg *Config) {
		cfg.VirtualNodesPerWeight = count
	}
}

// WithKeyMetrics enables or disables per-key hotspot accounting.
func WithKeyMetrics(enabled bool) Option {
	return func(cfg *Config) {
		cfg.TrackKeyMetrics = enabled
	}
}

func validateConfig(cfg *Config) error {
	if math.IsNaN(cfg.LoadFactor) || math.IsInf(cfg.LoadFactor, 0) || cfg.LoadFactor <= 1 {
		return fmt.Errorf("%w: load factor c must be finite and > 1, got %v", ErrInvalidConfig, cfg.LoadFactor)
	}
	if cfg.VirtualNodesPerWeight < 1 {
		return fmt.Errorf("%w: virtual nodes per weight must be >= 1", ErrInvalidConfig)
	}
	return nil
}

// NodeID uniquely identifies a physical backend node.
type NodeID string

// Zone identifies a failure domain such as an availability zone.
type Zone string

// Rack identifies a rack/top-of-rack failure domain inside a zone.
type Rack string

// NodeConfig is the immutable configuration used to add a node.
type NodeConfig struct {
	ID     NodeID
	Zone   Zone
	Rack   Rack
	Weight float64
}

func normalizeNodeConfig(cfg NodeConfig, virtualNodesPerWeight int) (NodeConfig, error) {
	if cfg.ID == "" {
		return cfg, fmt.Errorf("%w: node ID is required", ErrInvalidConfig)
	}
	if cfg.Weight == 0 {
		cfg.Weight = 1
	}
	if math.IsNaN(cfg.Weight) || math.IsInf(cfg.Weight, 0) || cfg.Weight <= 0 {
		return cfg, fmt.Errorf("%w: node %q weight must be finite and positive", ErrInvalidConfig, cfg.ID)
	}
	if virtualNodesPerWeight < 1 {
		return cfg, fmt.Errorf("%w: virtual nodes per weight must be >= 1", ErrInvalidConfig)
	}
	count := virtualNodeCount(cfg.Weight, virtualNodesPerWeight)
	if count > maxVirtualNodesPerNode {
		return cfg, fmt.Errorf("%w: node %q requests %d virtual nodes; reduce weight or density", ErrInvalidConfig, cfg.ID, count)
	}
	if cfg.Zone == "" {
		cfg.Zone = Zone("default-zone")
	}
	if cfg.Rack == "" {
		cfg.Rack = Rack(string(cfg.ID) + "-default-rack")
	}
	return cfg, nil
}

func virtualNodeCount(weight float64, perWeight int) int {
	count := int(math.Round(weight * float64(perWeight)))
	if count < 1 {
		return 1
	}
	return count
}
