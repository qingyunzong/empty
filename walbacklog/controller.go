package walbacklog

import (
	"context"
	"errors"
	"math"
	"sync/atomic"
	"time"
)

var ErrInvalidConfig = errors.New("walbacklog: invalid controller configuration")

type Config struct {
	InitialRate   float64
	MinRate       float64
	MaxRate       float64
	Burst         float64
	TargetBacklog int64
	LowBacklog    int64
	HardBacklog   int64
	IncreaseRate  float64
}

func DefaultConfig() Config {
	return Config{
		InitialRate:   1_000_000,
		MinRate:       10_000,
		MaxRate:       10_000_000,
		Burst:         1_000_000,
		TargetBacklog: 1 << 20,
		LowBacklog:    1 << 18,
		HardBacklog:   1 << 22,
		IncreaseRate:  100_000,
	}
}

func (c Config) Normalized() (Config, error) {
	if c.InitialRate <= 0 || c.MinRate <= 0 || c.MaxRate <= 0 {
		return c, ErrInvalidConfig
	}
	if c.MinRate > c.MaxRate || c.InitialRate < c.MinRate || c.InitialRate > c.MaxRate {
		return c, ErrInvalidConfig
	}
	if c.Burst < 0 {
		return c, ErrInvalidConfig
	}
	if c.TargetBacklog < 0 || c.LowBacklog < 0 || c.HardBacklog < 0 {
		return c, ErrInvalidConfig
	}
	if c.LowBacklog > c.TargetBacklog || c.HardBacklog < c.TargetBacklog {
		return c, ErrInvalidConfig
	}
	if c.IncreaseRate <= 0 {
		return c, ErrInvalidConfig
	}
	return c, nil
}

type RateSnapshot struct {
	Backlog   int64
	Rate      float64
	Tokens    float64
	UpdatedAt time.Time
}

type Stats struct {
	Backlog          int64
	Rate             float64
	Tokens           float64
	AdmittedRequests int64
	AdmittedWeight   int64
	Waiting          int64
	Adjustments      int64
}

type Controller struct {
	config Config

	backlog        atomic.Int64
	admitted       atomic.Int64
	admittedWeight atomic.Int64
	waiting        atomic.Int64
	adjustments    atomic.Int64

	rate      atomic.Uint64
	tokens    atomic.Uint64
	lastNanos atomic.Int64
}

func New(config Config) (*Controller, error) {
	normalized, err := config.Normalized()
	if err != nil {
		return nil, err
	}

	controller := &Controller{config: normalized}
	controller.rate.Store(math.Float64bits(normalized.InitialRate))
	controller.tokens.Store(math.Float64bits(normalized.Burst))
	controller.lastNanos.Store(time.Now().UnixNano())
	return controller, nil
}

func NewDefault() *Controller {
	controller, err := New(DefaultConfig())
	if err != nil {
		panic(err)
	}
	return controller
}

func (c *Controller) AddBacklog(weight int64) {
	if weight > 0 {
		c.backlog.Add(weight)
	}
}

func (c *Controller) ReleaseBacklog(weight int64) {
	if weight <= 0 {
		return
	}

	for {
		current := c.backlog.Load()
		if current <= weight {
			if c.backlog.CompareAndSwap(current, 0) {
				return
			}
			continue
		}
		if c.backlog.CompareAndSwap(current, current-weight) {
			return
		}
	}
}

func (c *Controller) Backlog() int64 {
	return c.backlog.Load()
}

func (c *Controller) Rate() float64 {
	return math.Float64frombits(c.rate.Load())
}

func (c *Controller) Tokens() float64 {
	return math.Float64frombits(c.tokens.Load())
}

func (c *Controller) Stats() Stats {
	return Stats{
		Backlog:          c.backlog.Load(),
		Rate:             c.Rate(),
		Tokens:           c.Tokens(),
		AdmittedRequests: c.admitted.Load(),
		AdmittedWeight:   c.admittedWeight.Load(),
		Waiting:          c.waiting.Load(),
		Adjustments:      c.adjustments.Load(),
	}
}

func (c *Controller) Reconcile() RateSnapshot {
	return c.reconcile(time.Now().UnixNano())
}

func (c *Controller) Run(ctx context.Context, interval time.Duration) {
	if interval <= 0 {
		interval = 10 * time.Millisecond
	}
	ticker := time.NewTicker(interval)
	defer ticker.Stop()

	for {
		select {
		case <-ctx.Done():
			return
		case <-ticker.C:
			c.Reconcile()
		}
	}
}

func (c *Controller) Acquire(ctx context.Context, weight int64) error {
	if weight <= 0 {
		return nil
	}
	if ctx == nil {
		ctx = context.Background()
	}

	for {
		if err := ctx.Err(); err != nil {
			return err
		}

		c.refill(time.Now().UnixNano())
		tokens := math.Float64frombits(c.tokens.Load())
		required := float64(weight)
		if c.config.Burst > 0 && required > c.config.Burst {
			required = c.config.Burst
		}
		if tokens >= required {
			nextTokens := tokens - float64(weight)
			if c.tokens.CompareAndSwap(math.Float64bits(tokens), math.Float64bits(nextTokens)) {
				c.admitted.Add(1)
				c.admittedWeight.Add(weight)
				return nil
			}
			continue
		}

		rate := math.Float64frombits(c.rate.Load())
		if rate <= 0 {
			return ErrInvalidConfig
		}
		deficit := required - tokens
		wait := time.Duration((deficit / rate) * float64(time.Second))
		if wait < time.Nanosecond {
			wait = time.Nanosecond
		}

		c.waiting.Add(1)
		timer := time.NewTimer(wait)
		select {
		case <-ctx.Done():
			timer.Stop()
			c.waiting.Add(-1)
			return ctx.Err()
		case <-timer.C:
			c.waiting.Add(-1)
		}
	}
}

func (c *Controller) refill(nowNanos int64) {
	for {
		lastNanos := c.lastNanos.Load()
		if nowNanos <= lastNanos {
			return
		}

		tokens := math.Float64frombits(c.tokens.Load())
		rate := math.Float64frombits(c.rate.Load())
		elapsedSeconds := float64(nowNanos-lastNanos) / float64(time.Second)
		nextTokens := tokens + elapsedSeconds*rate
		if nextTokens > c.config.Burst {
			nextTokens = c.config.Burst
		}

		if c.tokens.CompareAndSwap(math.Float64bits(tokens), math.Float64bits(nextTokens)) {
			c.lastNanos.Store(nowNanos)
			return
		}
	}
}

func (c *Controller) reconcile(nowNanos int64) RateSnapshot {
	backlog := c.backlog.Load()
	currentRate := math.Float64frombits(c.rate.Load())
	nextRate := currentRate

	switch {
	case c.config.HardBacklog > 0 && backlog >= c.config.HardBacklog:
		nextRate = c.config.MinRate
	case backlog > c.config.TargetBacklog:
		if c.config.TargetBacklog > 0 {
			ratio := float64(c.config.TargetBacklog) / float64(backlog)
			nextRate = currentRate * ratio
		} else {
			nextRate = c.config.MinRate
		}
		if nextRate < c.config.MinRate {
			nextRate = c.config.MinRate
		}
	case backlog <= c.config.LowBacklog:
		nextRate = currentRate + c.config.IncreaseRate
		if nextRate > c.config.MaxRate {
			nextRate = c.config.MaxRate
		}
	}

	if nextRate > c.config.MaxRate {
		nextRate = c.config.MaxRate
	}
	if nextRate < c.config.MinRate {
		nextRate = c.config.MinRate
	}

	c.rate.Store(math.Float64bits(nextRate))
	c.adjustments.Add(1)

	return RateSnapshot{
		Backlog:   backlog,
		Rate:      nextRate,
		Tokens:    c.Tokens(),
		UpdatedAt: time.Unix(0, nowNanos),
	}
}
