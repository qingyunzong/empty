package eviction_test

import (
	"context"
	"testing"
	"time"

	ev "prescreen.local/ps-2855dd9a1a"
)

// TestEngineObserveUsesClockAndLastReport exercises the clock-driven Observe
// path and the LastReport/Config accessors.
func TestEngineObserveUsesClockAndLastReport(t *testing.T) {
	current := testBaseTime
	cfg := ev.Config{
		HardThresholds: map[ev.Signal]ev.Threshold{
			ev.SignalMemoryAvailable: ev.MustParseThreshold("500Mi"),
		},
		SoftThresholds:           map[ev.Signal]ev.Threshold{},
		SoftGracePeriods:         map[ev.Signal]time.Duration{},
		MinimumReclaim:           map[ev.Signal]ev.Threshold{},
		PressureTransitionPeriod: 0,
	}
	engine := ev.MustNewEngine(cfg, ev.WithClock(func() time.Time { return current }))

	report := engine.Observe(memSnapshot(mi(400)))
	if !report.At.Equal(testBaseTime) {
		t.Fatalf("Observe used time %s, want %s", report.At, testBaseTime)
	}
	if engine.ConditionStatus(ev.ConditionMemoryPressure) != ev.ConditionTrue {
		t.Fatal("expected True after clock-driven breach")
	}
	last, ok := engine.LastReport()
	if !ok || !last.At.Equal(testBaseTime) {
		t.Fatalf("LastReport = %+v ok=%v", last.At, ok)
	}
	if got := engine.Config().PressureTransitionPeriod; got != 0 {
		t.Fatalf("Config accessor returned transition %s", got)
	}

	current = current.Add(time.Minute)
	report = engine.Observe(memSnapshot(mi(900)))
	if report.Conditions[ev.ConditionMemoryPressure].Status != ev.ConditionFalse {
		t.Fatal("zero transition period should clear once healthy")
	}
}

// TestManagerRunWithContainerImageGCOption exercises the Run (clock) entry
// point together with the WithContainerImageGC adapter option.
func TestManagerRunWithContainerImageGCOption(t *testing.T) {
	cfg := ev.Config{
		HardThresholds: map[ev.Signal]ev.Threshold{
			ev.SignalImageFSAvailable: ev.MustParseThreshold("10Gi"),
		},
		SoftThresholds:           map[ev.Signal]ev.Threshold{},
		SoftGracePeriods:         map[ev.Signal]time.Duration{},
		MinimumReclaim:           map[ev.Signal]ev.Threshold{},
		PressureTransitionPeriod: 0,
	}
	runtimeGC := &fakeRuntimeGC{}
	evictor := &recordingEvictor{}
	manager := ev.MustNewManager(cfg,
		ev.WithContainerImageGC(runtimeGC),
		ev.WithEvictor(evictor.evict),
		ev.WithManagerClock(func() time.Time { return testBaseTime }),
	)

	snapshot := ev.NodeSnapshot{Signals: map[ev.Signal]ev.SignalObservation{
		ev.SignalImageFSAvailable: {Available: gi(1)},
	}}
	pods := []*ev.Pod{
		newPod("img-victim", 0).container(ev.ContainerUsage{WritableLayerBytes: gi(5)}).build(),
	}
	result, err := manager.Run(context.Background(), snapshot, pods)
	if err != nil {
		t.Fatal(err)
	}
	if !result.At.Equal(testBaseTime) {
		t.Fatalf("Run timestamp = %s", result.At)
	}
	requireStringSlice(t, signalStrings(runtimeGC.imageCalls), []string{string(ev.SignalImageFSAvailable)}, "image GC routing via option")
	if len(runtimeGC.containerCalls) != 0 {
		t.Fatalf("container GC should not run for imagefs: %v", runtimeGC.containerCalls)
	}
	if len(evictor.calls) != 1 || evictor.calls[0].UID != "img-victim" || evictor.calls[0].GraceSeconds != 0 {
		t.Fatalf("evictor calls = %+v", evictor.calls)
	}
	if len(result.Plans) != 1 || !result.Plans[0].Satisfied {
		t.Fatalf("expected one satisfied imagefs plan: %+v", result.Plans)
	}
}

// TestManagerWithEngineOption verifies a shared pre-built engine is used.
func TestManagerWithEngineOption(t *testing.T) {
	cfg := ev.DefaultConfig()
	engine := ev.MustNewEngine(cfg)
	manager := ev.MustNewManager(cfg, ev.WithEngine(engine))
	if manager.Engine() != engine {
		t.Fatal("WithEngine option did not install the supplied engine")
	}
}

// TestManagerNilHooksDoesNotPanic ensures a decision-only manager (no GC or
// evictor hooks) still returns plans.
func TestManagerNilHooksDoesNotPanic(t *testing.T) {
	cfg := ev.Config{
		HardThresholds: map[ev.Signal]ev.Threshold{
			ev.SignalMemoryAvailable: ev.MustParseThreshold("500Mi"),
		},
		SoftThresholds:           map[ev.Signal]ev.Threshold{},
		SoftGracePeriods:         map[ev.Signal]time.Duration{},
		MinimumReclaim:           map[ev.Signal]ev.Threshold{},
		PressureTransitionPeriod: 0,
	}
	manager := ev.MustNewManager(cfg)
	result, err := manager.RunAt(context.Background(), testBaseTime, memSnapshot(mi(100)), []*ev.Pod{
		newPod("p", 0).memContainer(0, mi(10)).build(),
	})
	if err != nil {
		t.Fatal(err)
	}
	if len(result.Plans) != 1 || len(result.Executions) != 0 {
		t.Fatalf("expected one plan and no executions without hooks, got plans=%d execs=%d",
			len(result.Plans), len(result.Executions))
	}
}
