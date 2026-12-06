package eviction_test

import (
	"testing"
	"time"

	ev "prescreen.local/ps-2855dd9a1a"
)

func TestParseThresholdAbsolute(t *testing.T) {
	cases := []struct {
		input string
		want  int64
	}{
		{"500Mi", 500 * testMi},
		{"1Gi", testGi},
		{"1024Ki", testMi},
		{"1.5Gi", int64(1.5 * float64(testGi))},
		{"2Ti", 2 * testGi * 1024},
		{"500MiB", 500 * testMi},
		{"1K", 1000},
		{"1k", 1000},
		{"1M", 1_000_000},
		{"2G", 2_000_000_000},
		{"100", 100},
		{"4096B", 4096},
	}
	for _, tc := range cases {
		t.Run(tc.input, func(t *testing.T) {
			threshold, err := ev.ParseThreshold(tc.input)
			if err != nil {
				t.Fatalf("ParseThreshold(%q) unexpected error: %v", tc.input, err)
			}
			if threshold.IsPercent() {
				t.Fatalf("ParseThreshold(%q) marked as percent", tc.input)
			}
			if got := threshold.Absolute(); got != tc.want {
				t.Fatalf("ParseThreshold(%q) = %d, want %d", tc.input, got, tc.want)
			}
		})
	}
}

func TestParseThresholdPercent(t *testing.T) {
	threshold, err := ev.ParseThreshold("10%")
	if err != nil {
		t.Fatalf("ParseThreshold(10%%) error: %v", err)
	}
	if !threshold.IsPercent() || threshold.Percent() != 10 {
		t.Fatalf("unexpected percent threshold: %+v", threshold)
	}

	capacity := 100 * testGi
	resolved, err := threshold.Resolve(capacity)
	if err != nil {
		t.Fatalf("Resolve error: %v", err)
	}
	if resolved != 10*testGi {
		t.Fatalf("10%% of %d = %d, want %d", capacity, resolved, 10*testGi)
	}

	half, err := ev.ParseThreshold("0.5%")
	if err != nil {
		t.Fatal(err)
	}
	wantHalf := (testGi*5 + 999) / 1000 // ceil(0.5% of 1Gi)
	if got, _ := half.Resolve(testGi); got != wantHalf {
		t.Fatalf("0.5%% of 1Gi = %d, want ceil(%d)", got, wantHalf)
	}

	if _, err := threshold.Resolve(0); err == nil {
		t.Fatal("expected error resolving percentage without capacity")
	}
}

func TestParseThresholdInvalid(t *testing.T) {
	for _, input := range []string{"", "   ", "abc", "10X", "101%", "-1%", "1.2.3Mi", "999Zz"} {
		if _, err := ev.ParseThreshold(input); err == nil {
			t.Fatalf("ParseThreshold(%q) expected error", input)
		}
	}
}

func TestParseConfigSpec(t *testing.T) {
	spec := ev.ConfigSpec{
		HardThresholds: map[string]string{
			"memory.available": "500Mi",
			"nodefs.available": "10%",
			"pid.available":    "100",
		},
		SoftThresholds: map[string]string{
			"memory.available": "700Mi",
		},
		SoftGracePeriods: map[string]string{
			"memory.available": "30s",
		},
		MinimumReclaim: map[string]string{
			"memory.available": "200Mi",
			"nodefs.available": "5%",
		},
		PressureTransitionPeriod: "2m30s",
		MonitoringInterval:       "5s",
		MaxPodGracePeriodSeconds: 60,
	}
	cfg, err := ev.ParseConfig(spec, false)
	if err != nil {
		t.Fatalf("ParseConfig error: %v", err)
	}
	if got := cfg.HardThresholds[ev.SignalMemoryAvailable].MustResolve(0); got != 500*testMi {
		t.Fatalf("hard memory = %d", got)
	}
	if got := cfg.SoftThresholds[ev.SignalMemoryAvailable].MustResolve(0); got != 700*testMi {
		t.Fatalf("soft memory = %d", got)
	}
	if cfg.SoftGracePeriods[ev.SignalMemoryAvailable] != 30*time.Second {
		t.Fatalf("grace = %s", cfg.SoftGracePeriods[ev.SignalMemoryAvailable])
	}
	if got := cfg.MinimumReclaim[ev.SignalMemoryAvailable].MustResolve(0); got != 200*testMi {
		t.Fatalf("min reclaim memory = %d", got)
	}
	if got := cfg.MinimumReclaim[ev.SignalNodeFSAvailable].MustResolve(100 * testGi); got != 5*testGi {
		t.Fatalf("min reclaim nodefs percent = %d", got)
	}
	if cfg.PressureTransitionPeriod != 150*time.Second {
		t.Fatalf("transition = %s", cfg.PressureTransitionPeriod)
	}
	if cfg.MonitoringInterval != 5*time.Second {
		t.Fatalf("interval = %s", cfg.MonitoringInterval)
	}
	if cfg.MaxPodGracePeriodSeconds != 60 {
		t.Fatalf("max grace = %d", cfg.MaxPodGracePeriodSeconds)
	}
}

func TestParseConfigValidation(t *testing.T) {
	base := ev.ConfigSpec{
		HardThresholds: map[string]string{"memory.available": "500Mi"},
	}

	t.Run("soft without grace rejected", func(t *testing.T) {
		spec := base
		spec.SoftThresholds = map[string]string{"memory.available": "700Mi"}
		_, err := ev.ParseConfig(spec, false)
		if err == nil {
			t.Fatal("expected validation error for soft threshold without grace")
		}
	})

	t.Run("grace without soft rejected", func(t *testing.T) {
		spec := base
		spec.SoftGracePeriods = map[string]string{"memory.available": "30s"}
		_, err := ev.ParseConfig(spec, false)
		if err == nil {
			t.Fatal("expected validation error for grace without soft threshold")
		}
	})

	t.Run("unknown signal rejected", func(t *testing.T) {
		spec := base
		spec.HardThresholds = map[string]string{"cpu.available": "10%"}
		if _, err := ev.ParseConfig(spec, false); err == nil {
			t.Fatal("expected unknown signal error")
		}
	})

	t.Run("bad duration rejected", func(t *testing.T) {
		spec := base
		spec.PressureTransitionPeriod = "soon"
		if _, err := ev.ParseConfig(spec, false); err == nil {
			t.Fatal("expected duration parse error")
		}
	})
}

func TestDefaultConfigMatchesKubeletDefaults(t *testing.T) {
	cfg := ev.DefaultConfig()
	if err := cfg.Validate(); err != nil {
		t.Fatalf("default config invalid: %v", err)
	}
	wantHard := map[ev.Signal]int64{
		ev.SignalMemoryAvailable:  ev.MustParseThreshold("100Mi").MustResolve(0),
		ev.SignalNodeFSAvailable:  ev.MustParseThreshold("10%").MustResolve(100 * testGi),
		ev.SignalNodeFSInodesFree: ev.MustParseThreshold("5%").MustResolve(100000),
		ev.SignalImageFSAvailable: ev.MustParseThreshold("15%").MustResolve(100 * testGi),
		ev.SignalPIDAvailable:     ev.MustParseThreshold("100").MustResolve(0),
	}
	for signal, want := range wantHard {
		got := cfg.HardThresholds[signal]
		var capacity int64
		if got.IsPercent() {
			switch signal {
			case ev.SignalNodeFSInodesFree:
				capacity = 100000
			default:
				capacity = 100 * testGi
			}
		}
		resolved, err := got.Resolve(capacity)
		if err != nil {
			t.Fatalf("resolve %s: %v", signal, err)
		}
		if resolved != want {
			t.Fatalf("default hard %s = %d, want %d", signal, resolved, want)
		}
	}
	if cfg.PressureTransitionPeriod != 5*time.Minute {
		t.Fatalf("default transition period = %s", cfg.PressureTransitionPeriod)
	}
	if cfg.MonitoringInterval != 10*time.Second {
		t.Fatalf("default interval = %s", cfg.MonitoringInterval)
	}
}

func TestConfigCloneIsIndependent(t *testing.T) {
	cfg := ev.DefaultConfig()
	clone := cfg.Clone()
	clone.HardThresholds[ev.SignalPIDAvailable] = ev.MustParseThreshold("1")
	if cfg.HardThresholds[ev.SignalPIDAvailable].Absolute() != 100 {
		t.Fatal("Clone shared the HardThresholds map")
	}
}
