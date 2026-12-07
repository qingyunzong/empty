package chaosguard_test

import (
	"testing"

	"prescreen.local/ps-7b5173ea85/chaosguard"
)

func TestLatencyPercentileBoundaries(t *testing.T) {
	probe, err := chaosguard.NewProbe([]chaosguard.Assertion{
		{
			Kind:       chaosguard.AssertLatencyPercentile,
			Percentile: 99,
			Threshold:  100,
			Severity:   chaosguard.SeverityWarning,
			Name:       "p99 ceiling",
		},
	})
	if err != nil {
		t.Fatalf("NewProbe: %v", err)
	}

	samples := []float64{10, 20, 30, 40, 50, 60, 70, 80, 90, 100}
	report, err := probe.Evaluate(chaosguard.Telemetry{Tick: 1, LatencySamples: samples})
	if err != nil {
		t.Fatalf("Evaluate at boundary: %v", err)
	}
	if !report.Passed {
		t.Fatalf("exact threshold must pass, violations = %+v", report.Violations)
	}

	report, err = probe.Evaluate(chaosguard.Telemetry{
		Tick:           2,
		LatencySamples: append(append([]float64{}, samples...), 100.0001),
	})
	if err != nil {
		t.Fatalf("Evaluate above boundary: %v", err)
	}
	if report.Passed || len(report.Violations) != 1 || report.HasCritical {
		t.Fatalf("expected one warning violation, got %+v", report)
	}

	report, err = probe.Evaluate(chaosguard.Telemetry{Tick: 3})
	if err != nil {
		t.Fatalf("Evaluate empty: %v", err)
	}
	if report.Passed {
		t.Fatal("missing latency samples must fail the assertion")
	}
}

func TestErrorRateBoundary(t *testing.T) {
	probe, err := chaosguard.NewProbe([]chaosguard.Assertion{
		{Kind: chaosguard.AssertErrorRate, Threshold: 0.05, Severity: chaosguard.SeverityCritical},
	})
	if err != nil {
		t.Fatalf("NewProbe: %v", err)
	}

	report, err := probe.Evaluate(chaosguard.Telemetry{Tick: 1, RequestCount: 100, ErrorCount: 5})
	if err != nil {
		t.Fatalf("boundary evaluate: %v", err)
	}
	if !report.Passed || report.HasCritical {
		t.Fatalf("exact error-rate threshold must pass: %+v", report)
	}

	report, err = probe.Evaluate(chaosguard.Telemetry{Tick: 2, RequestCount: 100, ErrorCount: 6})
	if err != nil {
		t.Fatalf("over threshold evaluate: %v", err)
	}
	if report.Passed || !report.HasCritical || len(report.Violations) != 1 {
		t.Fatalf("expected critical violation, got %+v", report)
	}

	if _, err := probe.Evaluate(chaosguard.Telemetry{Tick: 3}); err != nil {
		t.Fatalf("zero request evaluate should return report, got error %v", err)
	}
}

func TestThroughputFloorBoundary(t *testing.T) {
	probe, err := chaosguard.NewProbe([]chaosguard.Assertion{
		{Kind: chaosguard.AssertThroughputFloor, Threshold: 250, Severity: chaosguard.SeverityWarning},
	})
	if err != nil {
		t.Fatalf("NewProbe: %v", err)
	}

	report, err := probe.Evaluate(chaosguard.Telemetry{Tick: 1, Throughput: 250})
	if err != nil {
		t.Fatalf("floor evaluate: %v", err)
	}
	if !report.Passed {
		t.Fatalf("throughput equal to floor must pass: %+v", report)
	}

	report, err = probe.Evaluate(chaosguard.Telemetry{Tick: 2, Throughput: 249.999})
	if err != nil {
		t.Fatalf("below floor evaluate: %v", err)
	}
	if report.Passed || len(report.Violations) != 1 {
		t.Fatalf("expected floor violation, got %+v", report)
	}
}

func TestNewProbeValidation(t *testing.T) {
	if _, err := chaosguard.NewProbe(nil); err == nil {
		t.Fatal("empty probe must be rejected")
	}
	if _, err := chaosguard.NewProbe([]chaosguard.Assertion{
		{Kind: chaosguard.AssertLatencyPercentile, Percentile: 0, Threshold: 1, Severity: chaosguard.SeverityWarning},
	}); err == nil {
		t.Fatal("zero percentile must be rejected")
	}
	if _, err := chaosguard.NewProbe([]chaosguard.Assertion{
		{Kind: chaosguard.AssertionKind(99), Threshold: 1, Severity: chaosguard.SeverityWarning},
	}); err == nil {
		t.Fatal("unknown assertion kind must be rejected")
	}
}

func TestVirtualClockMonotonic(t *testing.T) {
	clock := chaosguard.NewVirtualClock(10)
	if clock.Now() != 10 {
		t.Fatalf("initial tick = %d", clock.Now())
	}
	if clock.Advance(5) != 15 {
		t.Fatal("advance failed")
	}
	if clock.Advance(-99) != 15 {
		t.Fatal("negative advance must be ignored")
	}
}

func TestProbeAccessorsAndZeroRequests(t *testing.T) {
	assertions := []chaosguard.Assertion{
		{Kind: chaosguard.AssertErrorRate, Threshold: 0.1, Severity: chaosguard.SeverityWarning},
	}
	probe, err := chaosguard.NewProbe(assertions)
	if err != nil {
		t.Fatalf("NewProbe: %v", err)
	}
	returned := probe.Assertions()
	returned[0].Threshold = 999
	if probe.Assertions()[0].Threshold != 0.1 {
		t.Fatal("Assertions must return a defensive copy")
	}

	report, err := probe.Evaluate(chaosguard.Telemetry{Tick: 7})
	if err != nil {
		t.Fatalf("zero-request evaluation: %v", err)
	}
	if report.Passed || report.Tick != 7 || len(report.Violations) != 1 {
		t.Fatalf("zero-request report = %+v", report)
	}

	if _, err := chaosguard.NewProbe([]chaosguard.Assertion{
		{Kind: chaosguard.AssertErrorRate, Threshold: 0.1, Severity: chaosguard.Severity(0)},
	}); err == nil {
		t.Fatal("unknown severity must be rejected")
	}
}

func TestLatencyPercentileNearestRank(t *testing.T) {
	probe, err := chaosguard.NewProbe([]chaosguard.Assertion{
		{Kind: chaosguard.AssertLatencyPercentile, Percentile: 50, Threshold: 30, Severity: chaosguard.SeverityWarning},
	})
	if err != nil {
		t.Fatalf("NewProbe: %v", err)
	}
	report, err := probe.Evaluate(chaosguard.Telemetry{
		Tick:           1,
		LatencySamples: []float64{30, 10, 20},
	})
	if err != nil {
		t.Fatalf("Evaluate: %v", err)
	}
	if !report.Passed {
		t.Fatalf("nearest-rank median must pass: %+v", report)
	}
}
