package eviction_test

import (
	"testing"
	"time"

	ev "prescreen.local/ps-2855dd9a1a"
)

func softMemoryConfig(grace time.Duration, transition time.Duration, reclaim string) ev.Config {
	cfg := ev.Config{
		HardThresholds:           map[ev.Signal]ev.Threshold{},
		SoftThresholds:           map[ev.Signal]ev.Threshold{ev.SignalMemoryAvailable: ev.MustParseThreshold("500Mi")},
		SoftGracePeriods:         map[ev.Signal]time.Duration{ev.SignalMemoryAvailable: grace},
		MinimumReclaim:           map[ev.Signal]ev.Threshold{},
		PressureTransitionPeriod: transition,
		MonitoringInterval:       10 * time.Second,
	}
	if reclaim != "" {
		cfg.MinimumReclaim[ev.SignalMemoryAvailable] = ev.MustParseThreshold(reclaim)
	}
	return cfg
}

// TestSoftTimerResetsOnBriefRecovery is the headline timer test: a soft breach
// that accumulates almost the full grace period, then sees one healthy sample,
// must discard the episode and start the timer from zero.
func TestSoftTimerResetsOnBriefRecovery(t *testing.T) {
	engine := ev.MustNewEngine(softMemoryConfig(10*time.Second, 5*time.Minute, ""))
	t0 := testBaseTime

	// First breach episode starts at t0.
	report := engine.ObserveAt(t0, memSnapshot(mi(400)))
	state := report.Signals[ev.SignalMemoryAvailable]
	if state.SoftActive || state.SoftElapsed != 0 {
		t.Fatalf("initial breach: active=%v elapsed=%s, want inactive/0", state.SoftActive, state.SoftElapsed)
	}
	if got := engine.ConditionStatus(ev.ConditionMemoryPressure); got != ev.ConditionFalse {
		t.Fatalf("condition during soft grace = %s, want False", got)
	}

	// Five seconds of continuous breach.
	engine.ObserveAt(t0.Add(5*time.Second), memSnapshot(mi(400)))
	state, _ = engine.SignalState(ev.SignalMemoryAvailable)
	if state.SoftActive || state.SoftElapsed != 5*time.Second {
		t.Fatalf("at +5s: active=%v elapsed=%s", state.SoftActive, state.SoftElapsed)
	}

	// Brief recovery above the soft threshold at +8s resets the timer.
	engine.ObserveAt(t0.Add(8*time.Second), memSnapshot(mi(600)))
	state, _ = engine.SignalState(ev.SignalMemoryAvailable)
	if state.SoftBreached || state.SoftActive || state.SoftTimerStart != nil {
		t.Fatalf("recovery sample did not reset timer: breached=%v active=%v start=%v",
			state.SoftBreached, state.SoftActive, state.SoftTimerStart)
	}

	// A new breach episode begins at +9s.
	engine.ObserveAt(t0.Add(9*time.Second), memSnapshot(mi(400)))
	state, _ = engine.SignalState(ev.SignalMemoryAvailable)
	if state.SoftActive || state.SoftElapsed != 0 {
		t.Fatalf("new episode at +9s: active=%v elapsed=%s", state.SoftActive, state.SoftElapsed)
	}

	// At +15s the new episode is only 6s old; without the reset the original
	// episode would already be 15s old and active.
	report = engine.ObserveAt(t0.Add(15*time.Second), memSnapshot(mi(400)))
	state = report.Signals[ev.SignalMemoryAvailable]
	if state.SoftActive {
		t.Fatal("soft threshold activated despite mid-episode recovery reset")
	}
	if state.SoftElapsed != 6*time.Second {
		t.Fatalf("new episode elapsed at +15s = %s, want 6s", state.SoftElapsed)
	}
	if engine.ConditionStatus(ev.ConditionMemoryPressure) != ev.ConditionFalse {
		t.Fatal("MemoryPressure flipped True before the new grace period elapsed")
	}

	// Exactly 10s into the new episode (at +19s) the soft trigger fires.
	report = engine.ObserveAt(t0.Add(19*time.Second), memSnapshot(mi(400)))
	state = report.Signals[ev.SignalMemoryAvailable]
	if !state.SoftActive || state.Trigger != ev.TriggerSoft {
		t.Fatalf("at +19s: active=%v trigger=%s, want soft active", state.SoftActive, state.Trigger)
	}
	if engine.ConditionStatus(ev.ConditionMemoryPressure) != ev.ConditionTrue {
		t.Fatal("MemoryPressure should transition to True when soft grace expires")
	}
	var foundChange bool
	for _, change := range report.Changes {
		if change.Type == ev.ConditionMemoryPressure && change.From == ev.ConditionFalse && change.To == ev.ConditionTrue {
			foundChange = true
			if !change.At.Equal(t0.Add(19 * time.Second)) {
				t.Fatalf("transition at %s, want %s", change.At, t0.Add(19*time.Second))
			}
		}
	}
	if !foundChange {
		t.Fatalf("expected False->True MemoryPressure change in report: %+v", report.Changes)
	}
}

// TestSoftTimerBoundaryEquality checks that availability exactly equal to the
// threshold is not a breach (strict less-than, matching Kubelet).
func TestSoftTimerBoundaryEquality(t *testing.T) {
	engine := ev.MustNewEngine(softMemoryConfig(time.Second, time.Minute, ""))
	t0 := testBaseTime
	engine.ObserveAt(t0, memSnapshot(mi(500))) // exactly 500Mi
	state, _ := engine.SignalState(ev.SignalMemoryAvailable)
	if state.SoftBreached || state.SoftActive {
		t.Fatal("availability equal to threshold must not breach")
	}
	engine.ObserveAt(t0.Add(2*time.Second), memSnapshot(mi(499)))
	state, _ = engine.SignalState(ev.SignalMemoryAvailable)
	if !state.SoftBreached || state.SoftActive {
		t.Fatalf("499Mi at first breach tick: breached=%v active=%v", state.SoftBreached, state.SoftActive)
	}
	engine.ObserveAt(t0.Add(3*time.Second), memSnapshot(mi(499)))
	state, _ = engine.SignalState(ev.SignalMemoryAvailable)
	if !state.SoftActive {
		t.Fatal("499Mi must activate once the 1s grace elapses continuously")
	}
}

// TestHardThresholdImmediate verifies hard thresholds fire on the first sample
// with no grace timer and flip the condition immediately.
func TestHardThresholdImmediate(t *testing.T) {
	cfg := ev.Config{
		HardThresholds: map[ev.Signal]ev.Threshold{
			ev.SignalMemoryAvailable: ev.MustParseThreshold("500Mi"),
		},
		SoftThresholds:           map[ev.Signal]ev.Threshold{},
		SoftGracePeriods:         map[ev.Signal]time.Duration{},
		MinimumReclaim:           map[ev.Signal]ev.Threshold{},
		PressureTransitionPeriod: 5 * time.Minute,
	}
	engine := ev.MustNewEngine(cfg)
	report := engine.ObserveAt(testBaseTime, memSnapshot(mi(400)))
	state := report.Signals[ev.SignalMemoryAvailable]
	if !state.HardBreached || state.Trigger != ev.TriggerHard || state.EvictionActive != true {
		t.Fatalf("hard breach state wrong: %+v", state)
	}
	if len(report.ActiveSignals) != 1 || report.ActiveSignals[0] != ev.SignalMemoryAvailable {
		t.Fatalf("active signals = %v", report.ActiveSignals)
	}
	if engine.ConditionStatus(ev.ConditionMemoryPressure) != ev.ConditionTrue {
		t.Fatal("hard breach must set MemoryPressure=True immediately")
	}
}

// TestHysteresisTransitionPeriod keeps the condition True through the
// pressureTransitionPeriod dwell even after the signal reaches the safe water
// mark, and only flips False once the dwell completes continuously.
func TestHysteresisTransitionPeriod(t *testing.T) {
	cfg := ev.Config{
		HardThresholds: map[ev.Signal]ev.Threshold{
			ev.SignalMemoryAvailable: ev.MustParseThreshold("500Mi"),
		},
		SoftThresholds:   map[ev.Signal]ev.Threshold{},
		SoftGracePeriods: map[ev.Signal]time.Duration{},
		MinimumReclaim: map[ev.Signal]ev.Threshold{
			ev.SignalMemoryAvailable: ev.MustParseThreshold("200Mi"), // water = 700Mi
		},
		PressureTransitionPeriod: 5 * time.Minute,
	}
	engine := ev.MustNewEngine(cfg)
	t0 := testBaseTime

	// Pressure sets the condition True.
	engine.ObserveAt(t0, memSnapshot(mi(400)))
	if got := engine.ConditionStatus(ev.ConditionMemoryPressure); got != ev.ConditionTrue {
		t.Fatalf("after breach status=%s want True", got)
	}

	// Recover above the hard threshold (600Mi > 500Mi) but below the
	// threshold+minimumReclaim water mark (700Mi): hysteresis band, no dwell.
	report := engine.ObserveAt(t0.Add(30*time.Second), memSnapshot(mi(600)))
	cond := report.Conditions[ev.ConditionMemoryPressure]
	if cond.Status != ev.ConditionTrue || cond.RecoverySince != nil {
		t.Fatalf("in reclaim band: status=%s recoverySince=%v", cond.Status, cond.RecoverySince)
	}

	// Reach the safe water mark at +1m; the transition dwell starts.
	report = engine.ObserveAt(t0.Add(time.Minute), memSnapshot(mi(800)))
	cond = report.Conditions[ev.ConditionMemoryPressure]
	if cond.Status != ev.ConditionTrue || cond.RecoverySince == nil {
		t.Fatalf("at safe water: status=%s recoverySince=%v", cond.Status, cond.RecoverySince)
	}

	// Four minutes into the dwell: still True.
	report = engine.ObserveAt(t0.Add(5*time.Minute), memSnapshot(mi(800)))
	cond = report.Conditions[ev.ConditionMemoryPressure]
	if cond.Status != ev.ConditionTrue {
		t.Fatal("condition flipped before the transition period elapsed")
	}
	if cond.Dwell != 4*time.Minute || cond.DwellRemaining != time.Minute {
		t.Fatalf("dwell=%s remaining=%s, want 4m/1m", cond.Dwell, cond.DwellRemaining)
	}

	// One second before completion: still True.
	report = engine.ObserveAt(t0.Add(5*time.Minute+59*time.Second), memSnapshot(mi(800)))
	cond = report.Conditions[ev.ConditionMemoryPressure]
	if cond.Status != ev.ConditionTrue || cond.DwellRemaining != time.Second {
		t.Fatalf("1s before completion: status=%s remaining=%s", cond.Status, cond.DwellRemaining)
	}

	// Exactly five minutes of continuous safe water: flip to False.
	report = engine.ObserveAt(t0.Add(6*time.Minute), memSnapshot(mi(800)))
	if engine.ConditionStatus(ev.ConditionMemoryPressure) != ev.ConditionFalse {
		t.Fatal("condition should transition to False after full dwell")
	}
	var found bool
	for _, change := range report.Changes {
		if change.Type == ev.ConditionMemoryPressure && change.From == ev.ConditionTrue && change.To == ev.ConditionFalse {
			found = true
		}
	}
	if !found {
		t.Fatalf("missing True->False change: %+v", report.Changes)
	}
}

// TestHysteresisDwellResetsOnDip ensures a dip below the safe water mark
// restarts the transition dwell rather than counting the earlier recovery.
func TestHysteresisDwellResetsOnDip(t *testing.T) {
	cfg := ev.Config{
		HardThresholds: map[ev.Signal]ev.Threshold{
			ev.SignalMemoryAvailable: ev.MustParseThreshold("500Mi"),
		},
		SoftThresholds:   map[ev.Signal]ev.Threshold{},
		SoftGracePeriods: map[ev.Signal]time.Duration{},
		MinimumReclaim: map[ev.Signal]ev.Threshold{
			ev.SignalMemoryAvailable: ev.MustParseThreshold("200Mi"),
		},
		PressureTransitionPeriod: 5 * time.Minute,
	}
	engine := ev.MustNewEngine(cfg)
	t0 := testBaseTime

	engine.ObserveAt(t0, memSnapshot(mi(400)))                    // True
	engine.ObserveAt(t0.Add(1*time.Minute), memSnapshot(mi(800))) // dwell start
	engine.ObserveAt(t0.Add(4*time.Minute), memSnapshot(mi(600))) // dip into band: reset
	report := engine.ObserveAt(t0.Add(4*time.Minute+10*time.Second), memSnapshot(mi(800)))
	cond := report.Conditions[ev.ConditionMemoryPressure]
	if cond.RecoverySince == nil || !cond.RecoverySince.Equal(t0.Add(4*time.Minute+10*time.Second)) {
		t.Fatalf("recovery restart not recorded: %+v", cond.RecoverySince)
	}

	// Only 4m49s into the new dwell at +8m59s: must remain True.
	report = engine.ObserveAt(t0.Add(8*time.Minute+59*time.Second), memSnapshot(mi(800)))
	if report.Conditions[ev.ConditionMemoryPressure].Status != ev.ConditionTrue {
		t.Fatal("stale dwell from before the dip allowed an early clear")
	}

	// Five minutes after the restart: clear.
	report = engine.ObserveAt(t0.Add(9*time.Minute+10*time.Second), memSnapshot(mi(800)))
	if report.Conditions[ev.ConditionMemoryPressure].Status != ev.ConditionFalse {
		t.Fatal("condition did not clear after the restarted dwell completed")
	}
}

// TestMinimumReclaimBandWithZeroTransition checks that even with a zero
// transition period the condition stays True while availability is between the
// eviction threshold and threshold+minimumReclaim.
func TestMinimumReclaimBandWithZeroTransition(t *testing.T) {
	cfg := ev.Config{
		HardThresholds: map[ev.Signal]ev.Threshold{
			ev.SignalMemoryAvailable: ev.MustParseThreshold("500Mi"),
		},
		SoftThresholds:   map[ev.Signal]ev.Threshold{},
		SoftGracePeriods: map[ev.Signal]time.Duration{},
		MinimumReclaim: map[ev.Signal]ev.Threshold{
			ev.SignalMemoryAvailable: ev.MustParseThreshold("500Mi"), // water = 1000Mi
		},
		PressureTransitionPeriod: 0,
	}
	engine := ev.MustNewEngine(cfg)
	t0 := testBaseTime

	engine.ObserveAt(t0, memSnapshot(mi(400)))
	if engine.ConditionStatus(ev.ConditionMemoryPressure) != ev.ConditionTrue {
		t.Fatal("expected True after breach")
	}
	engine.ObserveAt(t0.Add(time.Second), memSnapshot(mi(700))) // in reclaim band
	if engine.ConditionStatus(ev.ConditionMemoryPressure) != ev.ConditionTrue {
		t.Fatal("condition must remain True inside threshold+minimumReclaim band")
	}
	report := engine.ObserveAt(t0.Add(2*time.Second), memSnapshot(mi(1000))) // at water
	if report.Conditions[ev.ConditionMemoryPressure].Status != ev.ConditionFalse {
		t.Fatal("with zero transition, reaching the water mark should clear immediately")
	}
}

// TestConditionSignalMapping verifies the three conditions are driven by the
// correct signal families.
func TestConditionSignalMapping(t *testing.T) {
	cfg := ev.Config{
		HardThresholds: map[ev.Signal]ev.Threshold{
			ev.SignalMemoryAvailable:  ev.MustParseThreshold("100Mi"),
			ev.SignalNodeFSAvailable:  ev.MustParseThreshold("10Gi"),
			ev.SignalNodeFSInodesFree: ev.MustParseThreshold("1000"),
			ev.SignalImageFSAvailable: ev.MustParseThreshold("10Gi"),
			ev.SignalPIDAvailable:     ev.MustParseThreshold("100"),
		},
		SoftThresholds:           map[ev.Signal]ev.Threshold{},
		SoftGracePeriods:         map[ev.Signal]time.Duration{},
		MinimumReclaim:           map[ev.Signal]ev.Threshold{},
		PressureTransitionPeriod: 0,
	}
	engine := ev.MustNewEngine(cfg)

	// nodefs.available breach drives DiskPressure only.
	snapshot := ev.NodeSnapshot{Signals: map[ev.Signal]ev.SignalObservation{
		ev.SignalNodeFSAvailable: {Available: gi(1), Capacity: 0},
	}}
	report := engine.ObserveAt(testBaseTime, snapshot)
	if report.Conditions[ev.ConditionDiskPressure].Status != ev.ConditionTrue {
		t.Fatal("nodefs.available breach must set DiskPressure")
	}
	if report.Conditions[ev.ConditionMemoryPressure].Status != ev.ConditionUnknown {
		t.Fatal("unobserved memory condition should stay Unknown")
	}

	// A full healthy-except-pid snapshot drives PIDPressure; Disk stays True
	// because nodefs is still breached in this snapshot? Here we supply a full
	// snapshot with nodefs healthy and pid breached: Disk should clear
	// immediately (transition=0, safe) and PID become True.
	full := diskSnapshot(gi(50), 1_000_000, gi(50)) // all disk healthy
	full.Signals[ev.SignalPIDAvailable] = ev.SignalObservation{Available: 10, Capacity: 0}
	report = engine.ObserveAt(testBaseTime.Add(time.Second), full)
	if report.Conditions[ev.ConditionPIDPressure].Status != ev.ConditionTrue {
		t.Fatal("pid.available breach must set PIDPressure")
	}
	if report.Conditions[ev.ConditionDiskPressure].Status != ev.ConditionFalse {
		t.Fatalf("healthy disk with zero transition should clear DiskPressure, got %s",
			report.Conditions[ev.ConditionDiskPressure].Status)
	}
	if report.Conditions[ev.ConditionMemoryPressure].Status != ev.ConditionFalse {
		t.Fatal("healthy memory should be False")
	}
	if len(report.ActiveSignals) != 1 || report.ActiveSignals[0] != ev.SignalPIDAvailable {
		t.Fatalf("active signals = %v, want only pid.available", report.ActiveSignals)
	}
}

// TestEngineRejectsInvalidConfig ensures validation errors surface at
// construction.
func TestEngineRejectsInvalidConfig(t *testing.T) {
	cfg := ev.Config{
		HardThresholds:   map[ev.Signal]ev.Threshold{},
		SoftThresholds:   map[ev.Signal]ev.Threshold{ev.SignalMemoryAvailable: ev.MustParseThreshold("500Mi")},
		SoftGracePeriods: map[ev.Signal]time.Duration{},
		MinimumReclaim:   map[ev.Signal]ev.Threshold{},
	}
	if _, err := ev.NewEngine(cfg); err == nil {
		t.Fatal("expected NewEngine to reject soft threshold without grace period")
	}
}
