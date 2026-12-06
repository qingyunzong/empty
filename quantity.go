// Package eviction implements a stdlib-only resource-pressure eviction
// decision and node-condition state machine modeled on the Kubernetes Kubelet
// Eviction Manager.
//
// It provides:
//   - Parsing of absolute (500Mi, 1Gi, 1000) and percentage (10%) threshold
//     and minimum-reclaim values;
//   - Per-signal continuous-breach timers for soft eviction thresholds and a
//     hysteretic MemoryPressure/DiskPressure/PIDPressure condition state
//     machine (evictionMinimumReclaim + evictionPressureTransitionPeriod);
//   - Kubelet-compatible layered Pod rankers for memory, nodefs, imagefs and
//     PID signals, including static/critical system-pod exemptions and
//     multi-container usage aggregation;
//   - A phased reclaim planner (container/image GC first, then ranked pod
//     eviction) with hard (gracePeriod=0) and soft
//     (min(podGrace, evictionMaxPodGracePeriod)) grace-period rules.
//
// The package has no third-party dependencies and is safe for concurrent use
// of an *Engine.
package eviction

import (
	"fmt"
	"math"
	"strconv"
	"strings"
)

// Threshold is a configured resource threshold. It is either an absolute
// amount expressed in the signal's native unit (bytes for memory and
// filesystem space, counts for inodes and PIDs) or a percentage of the node
// capacity observed for that signal.
//
// A Threshold is immutable after construction.
type Threshold struct {
	raw       string
	absolute  int64
	percent   float64
	isPercent bool
}

// ParseThreshold parses an eviction threshold or minimum-reclaim value.
//
// Supported forms:
//   - Absolute binary quantities: "500Mi", "1Gi", "2Ti", "1024Ki"
//     (also accepts the "KiB"/"MiB" spelling and bare "B");
//   - Absolute decimal quantities: "500K", "1M", "2G", "1000";
//   - Percentages of capacity: "10%", "10.5%".
func ParseThreshold(input string) (Threshold, error) {
	raw := strings.TrimSpace(input)
	if raw == "" {
		return Threshold{}, fmt.Errorf("eviction: empty threshold value")
	}
	if strings.HasSuffix(raw, "%") {
		number := strings.TrimSpace(strings.TrimSuffix(raw, "%"))
		percent, err := strconv.ParseFloat(number, 64)
		if err != nil {
			return Threshold{}, fmt.Errorf("eviction: invalid percentage threshold %q: %w", input, err)
		}
		if math.IsNaN(percent) || math.IsInf(percent, 0) || percent < 0 || percent > 100 {
			return Threshold{}, fmt.Errorf("eviction: percentage threshold %q must be within [0, 100]", input)
		}
		return Threshold{raw: raw, percent: percent, isPercent: true}, nil
	}
	amount, err := ParseAmount(raw)
	if err != nil {
		return Threshold{}, fmt.Errorf("eviction: invalid absolute threshold %q: %w", input, err)
	}
	return Threshold{raw: raw, absolute: amount}, nil
}

// MustParseThreshold parses a threshold or panics on error. It is intended for
// tests and static configuration construction.
func MustParseThreshold(input string) Threshold {
	t, err := ParseThreshold(input)
	if err != nil {
		panic(err)
	}
	return t
}

// ParseAmount parses an absolute quantity with an optional unit suffix.
// Binary suffixes (Ki, Mi, Gi, Ti, Pi, Ei) denote powers of two; decimal
// suffixes (K/k, M, G, T, P, E) denote powers of ten. A bare integer is
// interpreted as a raw count/byte value. Fractional mantissas are allowed
// (e.g. "1.5Gi") and rounded to the nearest whole unit.
func ParseAmount(input string) (int64, error) {
	s := strings.TrimSpace(input)
	if s == "" {
		return 0, fmt.Errorf("empty quantity")
	}

	// Split the numeric mantissa from the optional suffix. Unit suffixes start
	// with a letter; the mantissa may contain digits, '.', '+'/'-' and 'e'.
	split := len(s)
	for i, r := range s {
		if (r >= 'a' && r <= 'z') || (r >= 'A' && r <= 'Z') {
			split = i
			break
		}
	}
	mantissa := s[:split]
	suffix := s[split:]

	value, err := strconv.ParseFloat(mantissa, 64)
	if err != nil {
		return 0, fmt.Errorf("invalid numeric mantissa %q", mantissa)
	}
	if math.IsNaN(value) || math.IsInf(value, 0) {
		return 0, fmt.Errorf("quantity %q is not finite", input)
	}

	multiplier, err := unitMultiplier(suffix)
	if err != nil {
		return 0, err
	}
	scaled := value * multiplier
	if scaled >= float64(math.MaxInt64) {
		return 0, fmt.Errorf("quantity %q overflows int64", input)
	}
	return int64(math.Round(scaled)), nil
}

func unitMultiplier(suffix string) (float64, error) {
	switch suffix {
	case "", "B", "b":
		return 1, nil
	case "Ki", "KiB":
		return 1 << 10, nil
	case "Mi", "MiB":
		return 1 << 20, nil
	case "Gi", "GiB":
		return 1 << 30, nil
	case "Ti", "TiB":
		return 1 << 40, nil
	case "Pi", "PiB":
		return 1 << 50, nil
	case "Ei", "EiB":
		return 1 << 60, nil
	case "K", "k", "KB", "kB":
		return 1e3, nil
	case "M", "MB":
		return 1e6, nil
	case "G", "GB":
		return 1e9, nil
	case "T", "TB":
		return 1e12, nil
	case "P", "PB":
		return 1e15, nil
	case "E", "EB":
		return 1e18, nil
	case "m":
		// milli: retained for resource.Quantity compatibility; threshold
		// values in bytes/counts effectively round to zero.
		return 1e-3, nil
	default:
		return 0, fmt.Errorf("unknown unit suffix %q", suffix)
	}
}

// String returns the original configuration spelling.
func (t Threshold) String() string { return t.raw }

// IsPercent reports whether the threshold was configured as a percentage.
func (t Threshold) IsPercent() bool { return t.isPercent }

// Absolute returns the absolute value for an absolute threshold. For a
// percentage threshold it returns zero; use Resolve instead.
func (t Threshold) Absolute() int64 { return t.absolute }

// Percent returns the percentage value (0..100) for a percentage threshold.
func (t Threshold) Percent() float64 { return t.percent }

// Resolve returns the effective absolute threshold in the signal's native
// unit. Percentage thresholds are resolved against capacity; an error is
// returned when a percentage threshold has no usable capacity.
func (t Threshold) Resolve(capacity int64) (int64, error) {
	if !t.isPercent {
		return t.absolute, nil
	}
	if capacity <= 0 {
		return 0, fmt.Errorf("eviction: percentage threshold %q requires a positive node capacity, got %d", t.raw, capacity)
	}
	resolved := t.percent / 100 * float64(capacity)
	return int64(math.Ceil(resolved)), nil
}

// MustResolve is Resolve that panics on error.
func (t Threshold) MustResolve(capacity int64) int64 {
	v, err := t.Resolve(capacity)
	if err != nil {
		panic(err)
	}
	return v
}
