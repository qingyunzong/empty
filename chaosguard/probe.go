package chaosguard

import (
	"errors"
	"fmt"
	"sort"
)

// epsilon absorbs floating-point rounding while keeping limit comparisons
// deterministic.
const epsilon = 1e-9

// Severity classifies a steady-state assertion violation.
type Severity int

const (
	// SeverityWarning only contributes to the consecutive-failure counter.
	SeverityWarning Severity = iota + 1
	// SeverityCritical halts the drill immediately, regardless of K.
	SeverityCritical
)

// AssertionKind selects one of the three supported steady-state probes.
type AssertionKind int

const (
	// AssertLatencyPercentile bounds an upper latency percentile in the same
	// unit as Telemetry.LatencySamples (for example milliseconds).
	AssertLatencyPercentile AssertionKind = iota + 1
	// AssertErrorRate bounds an upper request error ratio in [0,1].
	AssertErrorRate
	// AssertThroughputFloor requires a minimum observed request throughput.
	AssertThroughputFloor
)

// Assertion is a declarative steady-state hypothesis. Percentile uses the
// nearest-rank method and must be within (0,100].
type Assertion struct {
	Kind       AssertionKind
	Percentile float64
	Threshold  float64
	Severity   Severity
	Name       string
}

// Telemetry is one virtual-clock probe observation.
type Telemetry struct {
	Tick           int64
	LatencySamples []float64
	RequestCount   int64
	ErrorCount     int64
	Throughput     float64
}

// Violation describes a single failed assertion at one observation.
type Violation struct {
	Assertion Assertion
	Observed  float64
	Message   string
}

// Report is the deterministic result of evaluating one Telemetry sample.
type Report struct {
	Tick        int64
	Passed      bool
	Violations  []Violation
	HasCritical bool
}

// Probe evaluates a fixed assertion list against telemetry observations.
type Probe struct {
	assertions []Assertion
}

// NewProbe validates and copies the supplied assertions.
func NewProbe(assertions []Assertion) (*Probe, error) {
	if len(assertions) == 0 {
		return nil, errors.New("chaosguard: at least one steady-state assertion is required")
	}
	copied := make([]Assertion, len(assertions))
	for i, a := range assertions {
		if a.Severity != SeverityWarning && a.Severity != SeverityCritical {
			return nil, fmt.Errorf("chaosguard: assertion %d has unknown severity", i)
		}
		switch a.Kind {
		case AssertLatencyPercentile:
			if a.Percentile <= 0 || a.Percentile > 100 {
				return nil, fmt.Errorf("chaosguard: latency percentile %.4f must be within (0,100]", a.Percentile)
			}
		case AssertErrorRate, AssertThroughputFloor:
		default:
			return nil, fmt.Errorf("chaosguard: assertion %d has unknown kind", i)
		}
		copied[i] = a
	}
	return &Probe{assertions: copied}, nil
}

// Assertions returns a defensive copy of the probe configuration.
func (p *Probe) Assertions() []Assertion {
	out := make([]Assertion, len(p.assertions))
	copy(out, p.assertions)
	return out
}

// Evaluate applies every assertion to one telemetry sample. Assertions are
// evaluated in configuration order, so reports are deterministic.
func (p *Probe) Evaluate(sample Telemetry) (Report, error) {
	report := Report{Tick: sample.Tick, Passed: true}
	for _, assertion := range p.assertions {
		observed, violation, err := p.evaluateOne(assertion, sample)
		if err != nil {
			return Report{}, err
		}
		if violation != nil {
			report.Passed = false
			report.Violations = append(report.Violations, Violation{
				Assertion: assertion,
				Observed:  observed,
				Message:   *violation,
			})
			if assertion.Severity == SeverityCritical {
				report.HasCritical = true
			}
		}
	}
	return report, nil
}

func (p *Probe) evaluateOne(assertion Assertion, sample Telemetry) (float64, *string, error) {
	switch assertion.Kind {
	case AssertLatencyPercentile:
		if len(sample.LatencySamples) == 0 {
			return 0, strPtr("no latency samples available"), nil
		}
		observed := percentile(sample.LatencySamples, assertion.Percentile)
		if observed > assertion.Threshold+epsilon {
			return observed, strPtr(fmt.Sprintf(
				"p%.2f latency %.4f exceeds threshold %.4f", assertion.Percentile, observed, assertion.Threshold)), nil
		}
		return observed, nil, nil
	case AssertErrorRate:
		if sample.RequestCount <= 0 {
			return 0, strPtr("error rate undefined: request count is zero"), nil
		}
		observed := float64(sample.ErrorCount) / float64(sample.RequestCount)
		if observed > assertion.Threshold+epsilon {
			return observed, strPtr(fmt.Sprintf(
				"error rate %.4f exceeds threshold %.4f", observed, assertion.Threshold)), nil
		}
		return observed, nil, nil
	case AssertThroughputFloor:
		observed := sample.Throughput
		if observed < assertion.Threshold-epsilon {
			return observed, strPtr(fmt.Sprintf(
				"throughput %.4f below floor %.4f", observed, assertion.Threshold)), nil
		}
		return observed, nil, nil
	default:
		return 0, nil, fmt.Errorf("chaosguard: unknown assertion kind %d", assertion.Kind)
	}
}

// percentile returns the nearest-rank percentile without mutating the caller's
// sample slice.
func percentile(samples []float64, p float64) float64 {
	sorted := make([]float64, len(samples))
	copy(sorted, samples)
	sort.Float64s(sorted)
	rank := (p / 100.0) * float64(len(sorted))
	index := int(rank)
	if float64(index) < rank {
		index++
	}
	if index < 1 {
		index = 1
	}
	if index > len(sorted) {
		index = len(sorted)
	}
	return sorted[index-1]
}

func strPtr(s string) *string { return &s }
