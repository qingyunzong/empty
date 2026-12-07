package chaosguard_test

import (
	"errors"
	"fmt"
	"reflect"
	"sync"
	"testing"

	"prescreen.local/ps-7b5173ea85/chaosguard"
)

func warningProbe() *chaosguard.Probe {
	probe, err := chaosguard.NewProbe([]chaosguard.Assertion{
		{Kind: chaosguard.AssertErrorRate, Threshold: 0.05, Severity: chaosguard.SeverityWarning},
	})
	if err != nil {
		panic(err)
	}
	return probe
}

func criticalProbe() *chaosguard.Probe {
	probe, err := chaosguard.NewProbe([]chaosguard.Assertion{
		{Kind: chaosguard.AssertErrorRate, Threshold: 0.05, Severity: chaosguard.SeverityCritical},
	})
	if err != nil {
		panic(err)
	}
	return probe
}

func healthyTelemetry(tick int64) chaosguard.Telemetry {
	return chaosguard.Telemetry{Tick: tick, RequestCount: 100, ErrorCount: 0, Throughput: 500}
}

func badTelemetry(tick int64) chaosguard.Telemetry {
	return chaosguard.Telemetry{Tick: tick, RequestCount: 100, ErrorCount: 50, Throughput: 500}
}

func TestReverseOrderRollbackOnEmergencyHalt(t *testing.T) {
	clock := chaosguard.NewVirtualClock(0)
	exp, err := chaosguard.NewExperiment(chaosguard.ExperimentConfig{
		ID:                "rollback-drill",
		FailureThresholdK: 2,
		Cooldown:          30,
	}, warningProbe(), clock)
	if err != nil {
		t.Fatalf("NewExperiment: %v", err)
	}
	if err := exp.Start(); err != nil {
		t.Fatalf("Start: %v", err)
	}
	if _, err := exp.PreCheck(healthyTelemetry(1)); err != nil {
		t.Fatalf("PreCheck: %v", err)
	}

	actions := []chaosguard.Action{
		{Sequence: 1, ActionType: "network-delay", Target: chaosguard.Target{Kind: chaosguard.TargetNode, NodeID: "order"}},
		{Sequence: 2, ActionType: "network-loss", Target: chaosguard.Target{Kind: chaosguard.TargetNode, NodeID: "payment"}},
		{Sequence: 3, ActionType: "disk-fill", Target: chaosguard.Target{Kind: chaosguard.TargetNode, NodeID: "ledger"}},
	}
	for _, action := range actions {
		if err := exp.Inject(action); err != nil {
			t.Fatalf("Inject: %v", err)
		}
	}

	if _, err := exp.ContinuousCheck(badTelemetry(2)); err != nil {
		t.Fatalf("first mismatch: %v", err)
	}
	if exp.State() != chaosguard.StateInjecting {
		t.Fatalf("state after one mismatch = %s", exp.State())
	}
	haltReport, err := exp.ContinuousCheck(badTelemetry(3))
	if err != nil {
		t.Fatalf("second mismatch: %v", err)
	}
	if haltReport.Passed {
		t.Fatal("halt report should record violations")
	}
	if exp.State() != chaosguard.StateEmergencyHalted {
		t.Fatalf("state after K mismatches = %s", exp.State())
	}

	rollback := exp.RollbackInstructions()
	if len(rollback) != 3 {
		t.Fatalf("rollback length = %d, want 3", len(rollback))
	}
	wantSequence := []int{3, 2, 1}
	gotSequence := []int{rollback[0].Sequence, rollback[1].Sequence, rollback[2].Sequence}
	if !reflect.DeepEqual(gotSequence, wantSequence) {
		t.Fatalf("rollback sequences = %v, want %v", gotSequence, wantSequence)
	}
	for i, instruction := range rollback {
		if instruction.Order != i+1 {
			t.Fatalf("rollback order = %d at index %d", instruction.Order, i)
		}
		wantCommand := fmt.Sprintf("rollback:%s:seq=%d", instruction.ActionType, instruction.Sequence)
		if instruction.Command != wantCommand {
			t.Fatalf("command = %q, want %q", instruction.Command, wantCommand)
		}
	}

	if !exp.InCooldown() {
		t.Fatal("experiment should remain inside cooldown immediately after halt")
	}
	clock.Advance(29)
	if !exp.InCooldown() {
		t.Fatal("cooldown must remain locked one tick before expiry")
	}
	clock.Advance(1)
	if exp.InCooldown() {
		t.Fatal("cooldown should release after the locked window")
	}
	if exp.State() != chaosguard.StateEmergencyHalted {
		t.Fatal("cooldown expiry must not leave the terminal halt state")
	}
}

func TestLateTelemetryCannotReverseTerminalHalt(t *testing.T) {
	clock := chaosguard.NewVirtualClock(0)
	exp, err := chaosguard.NewExperiment(chaosguard.ExperimentConfig{
		ID:                "late-telemetry",
		FailureThresholdK: 1,
		Cooldown:          10,
	}, warningProbe(), clock)
	if err != nil {
		t.Fatalf("NewExperiment: %v", err)
	}
	if err := exp.Start(); err != nil {
		t.Fatalf("Start: %v", err)
	}
	if _, err := exp.PreCheck(healthyTelemetry(1)); err != nil {
		t.Fatalf("PreCheck: %v", err)
	}
	if err := exp.Inject(chaosguard.Action{ActionType: "network-delay"}); err != nil {
		t.Fatalf("Inject: %v", err)
	}
	if _, err := exp.ContinuousCheck(badTelemetry(2)); err != nil {
		t.Fatalf("halt check: %v", err)
	}
	if exp.State() != chaosguard.StateEmergencyHalted {
		t.Fatalf("state = %s", exp.State())
	}
	transitionsBefore := exp.Transitions()
	rollbackBefore := exp.RollbackInstructions()

	clock.Advance(100)
	lateCalls := []func() error{
		func() error { _, callErr := exp.ContinuousCheck(healthyTelemetry(99)); return callErr },
		func() error { _, callErr := exp.PostCheck(healthyTelemetry(99)); return callErr },
		func() error { _, callErr := exp.PreCheck(healthyTelemetry(99)); return callErr },
		func() error { return exp.BeginRecovery() },
		func() error { return exp.Inject(chaosguard.Action{ActionType: "late"}) },
	}
	for _, call := range lateCalls {
		if callErr := call(); !errors.Is(callErr, chaosguard.ErrLateTelemetry) {
			t.Fatalf("late operation error = %v, want ErrLateTelemetry", callErr)
		}
	}
	if err := exp.Halt("another halt request"); err != nil {
		t.Fatalf("idempotent halt: %v", err)
	}
	if exp.State() != chaosguard.StateEmergencyHalted {
		t.Fatalf("state changed after late telemetry to %s", exp.State())
	}
	if !reflect.DeepEqual(exp.Transitions(), transitionsBefore) {
		t.Fatal("late telemetry appended an audit transition")
	}
	if !reflect.DeepEqual(exp.RollbackInstructions(), rollbackBefore) {
		t.Fatal("late telemetry altered the frozen rollback plan")
	}
}

func TestCriticalViolationHaltsImmediately(t *testing.T) {
	exp, err := chaosguard.NewExperiment(chaosguard.ExperimentConfig{
		ID:                "critical-drill",
		FailureThresholdK: 10,
	}, criticalProbe(), chaosguard.NewVirtualClock(0))
	if err != nil {
		t.Fatalf("NewExperiment: %v", err)
	}
	if err := exp.Start(); err != nil {
		t.Fatalf("Start: %v", err)
	}
	if _, err := exp.PreCheck(healthyTelemetry(1)); err != nil {
		t.Fatalf("PreCheck: %v", err)
	}
	report, err := exp.ContinuousCheck(badTelemetry(2))
	if err != nil {
		t.Fatalf("ContinuousCheck: %v", err)
	}
	if !report.HasCritical {
		t.Fatal("critical violation missing from report")
	}
	if exp.State() != chaosguard.StateEmergencyHalted {
		t.Fatalf("critical violation state = %s", exp.State())
	}
	if exp.ConsecutiveFailures() != 1 {
		t.Fatalf("consecutive failures = %d", exp.ConsecutiveFailures())
	}
}

func TestThreeStageHappyPathAndGraceBoundary(t *testing.T) {
	clock := chaosguard.NewVirtualClock(0)
	exp, err := chaosguard.NewExperiment(chaosguard.ExperimentConfig{
		ID:                "happy-drill",
		FailureThresholdK: 3,
		GracePeriod:       5,
	}, warningProbe(), clock)
	if err != nil {
		t.Fatalf("NewExperiment: %v", err)
	}

	if err := exp.Start(); err != nil {
		t.Fatalf("Start: %v", err)
	}
	pre, err := exp.PreCheck(healthyTelemetry(1))
	if err != nil || !pre.Passed || exp.State() != chaosguard.StateInjecting {
		t.Fatalf("PreCheck result = %+v state = %s err = %v", pre, exp.State(), err)
	}

	if _, err := exp.ContinuousCheck(badTelemetry(2)); err != nil {
		t.Fatalf("bad tick: %v", err)
	}
	if _, err := exp.ContinuousCheck(badTelemetry(3)); err != nil {
		t.Fatalf("bad tick: %v", err)
	}
	if exp.ConsecutiveFailures() != 2 {
		t.Fatalf("failure streak = %d", exp.ConsecutiveFailures())
	}
	if _, err := exp.ContinuousCheck(healthyTelemetry(4)); err != nil {
		t.Fatalf("recovery tick: %v", err)
	}
	if exp.ConsecutiveFailures() != 0 || exp.State() != chaosguard.StateInjecting {
		t.Fatalf("healthy tick did not reset streak, state = %s", exp.State())
	}

	if err := exp.BeginRecovery(); err != nil {
		t.Fatalf("BeginRecovery: %v", err)
	}
	if exp.State() != chaosguard.StateRecovering {
		t.Fatalf("state = %s", exp.State())
	}

	clock.Advance(4)
	post, err := exp.PostCheck(badTelemetry(5))
	if err != nil {
		t.Fatalf("post check inside grace: %v", err)
	}
	if post.Passed || exp.State() != chaosguard.StateRecovering {
		t.Fatalf("grace behavior = %s report = %+v", exp.State(), post)
	}

	clock.Advance(1)
	post, err = exp.PostCheck(badTelemetry(6))
	if err != nil {
		t.Fatalf("post check at grace expiry: %v", err)
	}
	if post.Passed || exp.State() != chaosguard.StateAborted {
		t.Fatalf("expected Aborted at grace expiry, got %s", exp.State())
	}

	transitions := exp.Transitions()
	want := []chaosguard.State{
		chaosguard.StatePending,
		chaosguard.StatePreCheck,
		chaosguard.StateInjecting,
		chaosguard.StateRecovering,
		chaosguard.StateAborted,
	}
	got := []chaosguard.State{transitions[0].From}
	for _, transition := range transitions {
		got = append(got, transition.To)
	}
	if !reflect.DeepEqual(got, want) {
		t.Fatalf("transition path = %v, want %v", got, want)
	}
}

func TestPreCheckFailuresAndInvalidTransitions(t *testing.T) {
	warning, err := chaosguard.NewExperiment(chaosguard.ExperimentConfig{
		ID: "warning-precheck", FailureThresholdK: 1,
	}, warningProbe(), chaosguard.NewVirtualClock(0))
	if err != nil {
		t.Fatalf("NewExperiment: %v", err)
	}
	if err := warning.Start(); err != nil {
		t.Fatalf("Start: %v", err)
	}
	if _, err := warning.PreCheck(badTelemetry(1)); err != nil {
		t.Fatalf("failed PreCheck: %v", err)
	}
	if warning.State() != chaosguard.StateAborted {
		t.Fatalf("warning pre-check failure state = %s", warning.State())
	}

	critical, err := chaosguard.NewExperiment(chaosguard.ExperimentConfig{
		ID: "critical-precheck", FailureThresholdK: 1,
	}, criticalProbe(), chaosguard.NewVirtualClock(0))
	if err != nil {
		t.Fatalf("NewExperiment: %v", err)
	}
	if err := critical.Start(); err != nil {
		t.Fatalf("Start: %v", err)
	}
	report, err := critical.PreCheck(badTelemetry(1))
	if err != nil {
		t.Fatalf("critical PreCheck: %v", err)
	}
	if report.Passed || critical.State() != chaosguard.StateEmergencyHalted {
		t.Fatalf("critical pre-check state = %s report = %+v", critical.State(), report)
	}

	idle, err := chaosguard.NewExperiment(chaosguard.ExperimentConfig{
		ID: "idle", FailureThresholdK: 1,
	}, warningProbe(), chaosguard.NewVirtualClock(0))
	if err != nil {
		t.Fatalf("NewExperiment: %v", err)
	}
	if err := idle.BeginRecovery(); !errors.Is(err, chaosguard.ErrInvalidTransition) {
		t.Fatalf("BeginRecovery from Pending error = %v", err)
	}
	if _, err := idle.ContinuousCheck(healthyTelemetry(1)); !errors.Is(err, chaosguard.ErrInvalidTransition) {
		t.Fatalf("ContinuousCheck from Pending error = %v", err)
	}
}

func TestConcurrentTelemetryAfterHaltIsSafe(t *testing.T) {
	exp, err := chaosguard.NewExperiment(chaosguard.ExperimentConfig{
		ID: "concurrent", FailureThresholdK: 1,
	}, warningProbe(), chaosguard.NewVirtualClock(0))
	if err != nil {
		t.Fatalf("NewExperiment: %v", err)
	}
	if err := exp.Start(); err != nil {
		t.Fatalf("Start: %v", err)
	}
	if _, err := exp.PreCheck(healthyTelemetry(1)); err != nil {
		t.Fatalf("PreCheck: %v", err)
	}
	if err := exp.Inject(chaosguard.Action{ActionType: "network-delay"}); err != nil {
		t.Fatalf("Inject: %v", err)
	}
	if _, err := exp.ContinuousCheck(badTelemetry(2)); err != nil {
		t.Fatalf("halt: %v", err)
	}

	var wg sync.WaitGroup
	for i := 0; i < 32; i++ {
		wg.Add(1)
		go func(tick int64) {
			defer wg.Done()
			_, _ = exp.ContinuousCheck(healthyTelemetry(tick))
			_ = exp.Halt("concurrent halt request")
			_ = exp.State()
			_ = exp.InCooldown()
		}(int64(i + 10))
	}
	wg.Wait()

	if exp.State() != chaosguard.StateEmergencyHalted {
		t.Fatalf("state after concurrent late telemetry = %s", exp.State())
	}
	if len(exp.RollbackInstructions()) != 1 {
		t.Fatalf("rollback plan = %+v", exp.RollbackInstructions())
	}
}

func TestCompletedPathRejectsFurtherOperations(t *testing.T) {
	clock := chaosguard.NewVirtualClock(0)
	exp, err := chaosguard.NewExperiment(chaosguard.ExperimentConfig{
		ID: "completed", FailureThresholdK: 2, GracePeriod: 10,
	}, warningProbe(), clock)
	if err != nil {
		t.Fatalf("NewExperiment: %v", err)
	}
	if err := exp.Start(); err != nil {
		t.Fatalf("Start: %v", err)
	}
	if _, err := exp.PreCheck(healthyTelemetry(1)); err != nil {
		t.Fatalf("PreCheck: %v", err)
	}
	if err := exp.Inject(chaosguard.Action{Sequence: 1, ActionType: "network-delay"}); err != nil {
		t.Fatalf("Inject: %v", err)
	}
	if err := exp.BeginRecovery(); err != nil {
		t.Fatalf("BeginRecovery: %v", err)
	}
	clock.Advance(2)
	if _, err := exp.PostCheck(healthyTelemetry(3)); err != nil {
		t.Fatalf("PostCheck: %v", err)
	}
	if exp.State() != chaosguard.StateCompleted {
		t.Fatalf("state = %s", exp.State())
	}
	if _, err := exp.PostCheck(healthyTelemetry(4)); !errors.Is(err, chaosguard.ErrLateTelemetry) {
		t.Fatalf("post-halt PostCheck error = %v", err)
	}
	if err := exp.Halt("cannot halt completed"); !errors.Is(err, chaosguard.ErrInvalidTransition) {
		t.Fatalf("halt completed error = %v", err)
	}
	if exp.InCooldown() {
		t.Fatal("completed experiments do not hold a halt cooldown")
	}
	if len(exp.RollbackInstructions()) != 1 {
		t.Fatalf("recovery rollback plan = %+v", exp.RollbackInstructions())
	}
}

func TestManualHaltFromPreCheckAndZeroRollback(t *testing.T) {
	exp, err := chaosguard.NewExperiment(chaosguard.ExperimentConfig{
		ID: "manual-halt", FailureThresholdK: 1, Cooldown: 4,
	}, warningProbe(), chaosguard.NewVirtualClock(0))
	if err != nil {
		t.Fatalf("NewExperiment: %v", err)
	}
	if err := exp.Start(); err != nil {
		t.Fatalf("Start: %v", err)
	}
	if err := exp.Halt("operator emergency stop"); err != nil {
		t.Fatalf("Halt: %v", err)
	}
	if exp.State() != chaosguard.StateEmergencyHalted {
		t.Fatalf("state = %s", exp.State())
	}
	if len(exp.RollbackInstructions()) != 0 {
		t.Fatalf("no actions injected, rollback = %+v", exp.RollbackInstructions())
	}
	if err := exp.Halt("duplicate halt"); err != nil {
		t.Fatalf("idempotent re-halt: %v", err)
	}
	if err := exp.Start(); !errors.Is(err, chaosguard.ErrInvalidTransition) {
		t.Fatalf("restart after halt error = %v", err)
	}
	if _, err := exp.PreCheck(healthyTelemetry(1)); !errors.Is(err, chaosguard.ErrLateTelemetry) {
		t.Fatalf("late PreCheck error = %v", err)
	}
}

func TestCriticalPostCheckHaltsAndStateNames(t *testing.T) {
	exp, err := chaosguard.NewExperiment(chaosguard.ExperimentConfig{
		ID: "critical-post", FailureThresholdK: 1,
	}, criticalProbe(), chaosguard.NewVirtualClock(0))
	if err != nil {
		t.Fatalf("NewExperiment: %v", err)
	}
	if err := exp.Start(); err != nil {
		t.Fatalf("Start: %v", err)
	}
	if _, err := exp.PreCheck(healthyTelemetry(1)); err != nil {
		t.Fatalf("PreCheck: %v", err)
	}
	if err := exp.BeginRecovery(); err != nil {
		t.Fatalf("BeginRecovery: %v", err)
	}
	report, err := exp.PostCheck(badTelemetry(2))
	if err != nil {
		t.Fatalf("PostCheck: %v", err)
	}
	if report.Passed || !report.HasCritical || exp.State() != chaosguard.StateEmergencyHalted {
		t.Fatalf("critical post-check = %+v state = %s", report, exp.State())
	}

	names := map[chaosguard.State]string{
		chaosguard.StatePending:         "Pending",
		chaosguard.StatePreCheck:        "PreCheck",
		chaosguard.StateInjecting:       "Injecting",
		chaosguard.StateRecovering:      "Recovering",
		chaosguard.StateCompleted:       "Completed",
		chaosguard.StateAborted:         "Aborted",
		chaosguard.StateEmergencyHalted: "EmergencyHalted",
		chaosguard.State(99):            "Unknown(99)",
	}
	for state, want := range names {
		if state.String() != want {
			t.Fatalf("state %d string = %q, want %q", state, state.String(), want)
		}
	}
}

func TestNewExperimentValidationAndAutoSequence(t *testing.T) {
	if _, err := chaosguard.NewExperiment(chaosguard.ExperimentConfig{ID: ""}, warningProbe(), nil); err == nil {
		t.Fatal("empty experiment id must be rejected")
	}
	if _, err := chaosguard.NewExperiment(chaosguard.ExperimentConfig{ID: "no-probe"}, nil, nil); err == nil {
		t.Fatal("nil probe must be rejected")
	}
	exp, err := chaosguard.NewExperiment(chaosguard.ExperimentConfig{
		ID: "defaults", FailureThresholdK: 0, GracePeriod: -1, Cooldown: -5,
	}, warningProbe(), nil)
	if err != nil {
		t.Fatalf("defaulting constructor: %v", err)
	}
	if exp.ID() != "defaults" || exp.State() != chaosguard.StatePending {
		t.Fatalf("default experiment = %s / %s", exp.ID(), exp.State())
	}
	if err := exp.Start(); err != nil {
		t.Fatalf("Start: %v", err)
	}
	if _, err := exp.PreCheck(healthyTelemetry(1)); err != nil {
		t.Fatalf("PreCheck: %v", err)
	}
	if err := exp.Inject(chaosguard.Action{ActionType: "auto"}); err != nil {
		t.Fatalf("Inject auto-sequence: %v", err)
	}
	if exp.InjectedActions()[0].Sequence != 1 {
		t.Fatalf("auto sequence = %d", exp.InjectedActions()[0].Sequence)
	}
}
