package eviction_test

import (
	"context"
	"errors"
	"testing"
	"time"

	ev "prescreen.local/ps-2855dd9a1a"
)

func cfgWithReclaim(threshold, reclaim string, maxGrace int64) ev.Config {
	cfg := ev.Config{
		HardThresholds: map[ev.Signal]ev.Threshold{
			ev.SignalNodeFSAvailable: ev.MustParseThreshold(threshold),
		},
		SoftThresholds:           map[ev.Signal]ev.Threshold{},
		SoftGracePeriods:         map[ev.Signal]time.Duration{},
		MinimumReclaim:           map[ev.Signal]ev.Threshold{},
		PressureTransitionPeriod: 0,
		MaxPodGracePeriodSeconds: maxGrace,
	}
	if reclaim != "" {
		cfg.MinimumReclaim[ev.SignalNodeFSAvailable] = ev.MustParseThreshold(reclaim)
	}
	return cfg
}

// TestPlanGCOnlyReachesSafeWater verifies the GC-first phase succeeds without
// any pod eviction when reclaimed space reaches threshold+minimumReclaim.
func TestPlanGCOnlyReachesSafeWater(t *testing.T) {
	cfg := cfgWithReclaim("10Gi", "2Gi", 60)
	obs := ev.SignalObservation{Available: gi(2)}
	pods := []*ev.Pod{
		newPod("big", 0).volume(ev.VolumeUsage{EmptyDirBytes: gi(100)}).build(),
	}
	plan, err := ev.PlanReclaim(cfg, ev.SignalNodeFSAvailable, obs, ev.TriggerHard, pods, true, gi(11), nil)
	if err != nil {
		t.Fatalf("PlanReclaim error: %v", err)
	}
	if !plan.GCAttempted || plan.GCFreed != gi(11) {
		t.Fatalf("GC accounting wrong: %+v", plan)
	}
	if plan.SafeWater != gi(12) || plan.AfterGCAvailable != gi(13) {
		t.Fatalf("water=%d afterGC=%d want 12Gi/13Gi", plan.SafeWater, plan.AfterGCAvailable)
	}
	if !plan.GCReachedTarget || !plan.Satisfied {
		t.Fatalf("GC alone should satisfy: %+v", plan)
	}
	if len(plan.Decisions) != 0 {
		t.Fatalf("expected no eviction decisions, got %d", len(plan.Decisions))
	}
}

// TestPlanEvictsRankedPodsUntilSafe verifies one-by-one ranked eviction stops
// exactly at the safe water mark and hard triggers force grace=0.
func TestPlanEvictsRankedPodsUntilSafe(t *testing.T) {
	cfg := cfgWithReclaim("10Gi", "0", 60)
	obs := ev.SignalObservation{Available: gi(1)}
	pods := []*ev.Pod{
		newPod("p1", 0).container(ev.ContainerUsage{WritableLayerBytes: gi(5)}).build(),
		newPod("p2", 0).container(ev.ContainerUsage{WritableLayerBytes: gi(4)}).build(),
		newPod("p3", 0).container(ev.ContainerUsage{WritableLayerBytes: gi(1)}).build(),
	}
	plan, err := ev.PlanReclaim(cfg, ev.SignalNodeFSAvailable, obs, ev.TriggerHard, pods, true, gi(2), nil)
	if err != nil {
		t.Fatal(err)
	}
	if plan.SafeWater != gi(10) || plan.AfterGCAvailable != gi(3) {
		t.Fatalf("unexpected water/afterGC: %d/%d", plan.SafeWater, plan.AfterGCAvailable)
	}
	if len(plan.Decisions) != 2 {
		t.Fatalf("decisions = %d, want 2: %+v", len(plan.Decisions), plan.Decisions)
	}
	if plan.Decisions[0].Pod.UID != "p1" || plan.Decisions[1].Pod.UID != "p2" {
		t.Fatalf("decision order = %s, %s", plan.Decisions[0].Pod.UID, plan.Decisions[1].Pod.UID)
	}
	for _, decision := range plan.Decisions {
		if decision.GracePeriodSeconds != 0 {
			t.Fatalf("hard eviction of %s grace = %d, want 0", decision.Pod.UID, decision.GracePeriodSeconds)
		}
	}
	if plan.Decisions[0].ReclaimAmount != gi(5) || plan.Decisions[1].ReclaimAmount != gi(4) {
		t.Fatalf("reclaim amounts wrong: %d/%d", plan.Decisions[0].ReclaimAmount, plan.Decisions[1].ReclaimAmount)
	}
	if !plan.Satisfied || plan.ProjectedAvailable != gi(12) {
		t.Fatalf("plan should be satisfied at 12Gi projected, got satisfied=%v projected=%d",
			plan.Satisfied, plan.ProjectedAvailable)
	}
	// p3 remains a candidate but is not selected.
	candidateUIDs := rankedUIDs(ev.RankResultFor(ev.SignalNodeFSAvailable, pods))
	requireStringSlice(t, candidateUIDs, []string{"p1", "p2", "p3"}, "candidate ranking")
}

// TestPlanSoftGraceCap verifies soft decisions use min(pod grace, cap).
func TestPlanSoftGraceCap(t *testing.T) {
	cfg := ev.Config{
		HardThresholds:           map[ev.Signal]ev.Threshold{},
		SoftThresholds:           map[ev.Signal]ev.Threshold{ev.SignalNodeFSAvailable: ev.MustParseThreshold("20Gi")},
		SoftGracePeriods:         map[ev.Signal]time.Duration{ev.SignalNodeFSAvailable: time.Second},
		MinimumReclaim:           map[ev.Signal]ev.Threshold{},
		PressureTransitionPeriod: 0,
		MaxPodGracePeriodSeconds: 60,
	}
	obs := ev.SignalObservation{Available: 0}
	pods := []*ev.Pod{
		newPod("a-g300", 0).graceSeconds(300).container(ev.ContainerUsage{WritableLayerBytes: gi(6)}).build(),
		newPod("b-gnil", 0).container(ev.ContainerUsage{WritableLayerBytes: gi(6)}).build(),
		newPod("c-g60", 0).graceSeconds(60).container(ev.ContainerUsage{WritableLayerBytes: gi(6)}).build(),
		newPod("d-g10", 0).graceSeconds(10).container(ev.ContainerUsage{WritableLayerBytes: gi(6)}).build(),
	}
	plan, err := ev.PlanReclaim(cfg, ev.SignalNodeFSAvailable, obs, ev.TriggerSoft, pods, false, 0, nil)
	if err != nil {
		t.Fatal(err)
	}
	wantGrace := map[string]int64{
		"a-g300": 60, // min(300, 60)
		"b-gnil": 30, // default pod grace 30, cap 60
		"c-g60":  60, // min(60, 60)
		"d-g10":  10, // min(10, 60)
	}
	if len(plan.Decisions) != 4 {
		t.Fatalf("decisions = %d, want 4", len(plan.Decisions))
	}
	for _, decision := range plan.Decisions {
		want := wantGrace[decision.Pod.UID]
		if decision.GracePeriodSeconds != want {
			t.Fatalf("soft grace for %s = %d, want %d", decision.Pod.UID, decision.GracePeriodSeconds, want)
		}
		if decision.Trigger != ev.TriggerSoft {
			t.Fatalf("decision trigger = %s", decision.Trigger)
		}
	}
}

// TestPlanExhaustedCandidates reports unsatisfied when even evicting all pods
// cannot reach the water mark.
func TestPlanExhaustedCandidates(t *testing.T) {
	cfg := ev.Config{
		HardThresholds: map[ev.Signal]ev.Threshold{
			ev.SignalImageFSAvailable: ev.MustParseThreshold("100Gi"),
		},
		SoftThresholds:           map[ev.Signal]ev.Threshold{},
		SoftGracePeriods:         map[ev.Signal]time.Duration{},
		MinimumReclaim:           map[ev.Signal]ev.Threshold{},
		PressureTransitionPeriod: 0,
	}
	plan, err := ev.PlanReclaim(cfg, ev.SignalImageFSAvailable,
		ev.SignalObservation{Available: 0}, ev.TriggerHard,
		[]*ev.Pod{newPod("tiny", 0).container(ev.ContainerUsage{WritableLayerBytes: mi(1)}).build()},
		false, 0, nil)
	if err != nil {
		t.Fatal(err)
	}
	if plan.Satisfied {
		t.Fatal("plan should not be satisfied when candidates are exhausted")
	}
	if len(plan.Decisions) != 1 || plan.ProjectedAvailable != mi(1) {
		t.Fatalf("unexpected exhausted plan: %+v", plan)
	}
}

// TestManagerDiskCycleOrderingAndGraces drives the full GC -> plan -> evict
// pipeline through Manager.RunAt and asserts hook order and grace values.
func TestManagerDiskCycleOrderingAndGraces(t *testing.T) {
	cfg := cfgWithReclaim("10Gi", "2Gi", 60) // safe water 12Gi
	gc := newRecordingGC(map[ev.Signal]int64{ev.SignalNodeFSAvailable: gi(1)})
	evictor := &recordingEvictor{}

	var order []string
	gcHook := func(ctx context.Context, signal ev.Signal) (int64, error) {
		order = append(order, "gc:"+string(signal))
		return gc.gc(ctx, signal)
	}
	evictHook := func(ctx context.Context, pod *ev.Pod, grace int64) error {
		order = append(order, "evict:"+pod.UID)
		return evictor.evict(ctx, pod, grace)
	}
	manager, err := ev.NewManager(cfg, ev.WithGCFunc(gcHook), ev.WithEvictor(evictHook))
	if err != nil {
		t.Fatal(err)
	}

	pods := []*ev.Pod{
		newPod("p1", 0).container(ev.ContainerUsage{WritableLayerBytes: gi(8)}).build(),
		newPod("p2", 0).container(ev.ContainerUsage{WritableLayerBytes: gi(4)}).build(),
	}
	snapshot := ev.NodeSnapshot{Signals: map[ev.Signal]ev.SignalObservation{
		ev.SignalNodeFSAvailable: {Available: gi(1)},
	}}
	result, err := manager.RunAt(context.Background(), testBaseTime, snapshot, pods)
	if err != nil {
		t.Fatal(err)
	}

	if len(result.Plans) != 1 {
		t.Fatalf("plans = %d, want 1", len(result.Plans))
	}
	plan := result.Plans[0]
	if plan.Trigger != ev.TriggerHard || !plan.Satisfied {
		t.Fatalf("plan trigger=%s satisfied=%v", plan.Trigger, plan.Satisfied)
	}
	requireStringSlice(t, signalStrings(gc.calls), []string{string(ev.SignalNodeFSAvailable)}, "GC calls")
	requireStringSlice(t, order, []string{
		"gc:nodefs.available",
		"evict:p1",
		"evict:p2",
	}, "hook ordering")
	if len(evictor.calls) != 2 {
		t.Fatalf("evictor calls = %d, want 2", len(evictor.calls))
	}
	for _, call := range evictor.calls {
		if call.GraceSeconds != 0 {
			t.Fatalf("hard cycle eviction %s grace = %d, want 0", call.UID, call.GraceSeconds)
		}
	}
	if manager.Engine().ConditionStatus(ev.ConditionDiskPressure) != ev.ConditionTrue {
		t.Fatal("DiskPressure should be True after hard breach")
	}
}

// TestManagerGCOnlySkipsEviction asserts a sufficient GC pass never invokes
// the evictor.
func TestManagerGCOnlySkipsEviction(t *testing.T) {
	cfg := cfgWithReclaim("10Gi", "0", 60)
	gc := newRecordingGC(map[ev.Signal]int64{ev.SignalNodeFSAvailable: gi(20)})
	evictor := &recordingEvictor{}
	manager := ev.MustNewManager(cfg,
		ev.WithGCFunc(gc.gc),
		ev.WithEvictor(evictor.evict),
	)
	snapshot := ev.NodeSnapshot{Signals: map[ev.Signal]ev.SignalObservation{
		ev.SignalNodeFSAvailable: {Available: gi(1)},
	}}
	result, err := manager.RunAt(context.Background(), testBaseTime, snapshot, []*ev.Pod{
		newPod("x", 0).container(ev.ContainerUsage{WritableLayerBytes: gi(1)}).build(),
	})
	if err != nil {
		t.Fatal(err)
	}
	if len(evictor.calls) != 0 {
		t.Fatalf("evictor called %v despite GC reaching target", evictor.calls)
	}
	if len(result.Executions) != 0 || !result.Plans[0].GCReachedTarget {
		t.Fatalf("unexpected executions/plan: %+v", result.Plans[0])
	}
}

// TestManagerSoftCycleWaitsForGraceAndCapsGrace drives the soft timer through
// the Manager: no cycle before the grace expires, then a soft cycle with the
// capped grace period.
func TestManagerSoftCycleWaitsForGraceAndCapsGrace(t *testing.T) {
	cfg := ev.Config{
		HardThresholds:           map[ev.Signal]ev.Threshold{},
		SoftThresholds:           map[ev.Signal]ev.Threshold{ev.SignalNodeFSAvailable: ev.MustParseThreshold("10Gi")},
		SoftGracePeriods:         map[ev.Signal]time.Duration{ev.SignalNodeFSAvailable: 10 * time.Second},
		MinimumReclaim:           map[ev.Signal]ev.Threshold{},
		PressureTransitionPeriod: 5 * time.Minute,
		MaxPodGracePeriodSeconds: 60,
	}
	gc := newRecordingGC(map[ev.Signal]int64{ev.SignalNodeFSAvailable: 0})
	evictor := &recordingEvictor{}
	manager := ev.MustNewManager(cfg, ev.WithGCFunc(gc.gc), ev.WithEvictor(evictor.evict))

	pods := []*ev.Pod{
		newPod("soft-big", 0).graceSeconds(300).
			container(ev.ContainerUsage{WritableLayerBytes: gi(20)}).build(),
	}
	snapshot := ev.NodeSnapshot{Signals: map[ev.Signal]ev.SignalObservation{
		ev.SignalNodeFSAvailable: {Available: gi(1)},
	}}

	// At t0 and +5s the soft grace has not elapsed: no cycle at all.
	for _, offset := range []time.Duration{0, 5 * time.Second} {
		result, err := manager.RunAt(context.Background(), testBaseTime.Add(offset), snapshot, pods)
		if err != nil {
			t.Fatal(err)
		}
		if len(result.Plans) != 0 {
			t.Fatalf("offset %s: unexpected plans before grace expiry", offset)
		}
	}
	if len(gc.calls) != 0 || len(evictor.calls) != 0 {
		t.Fatal("hooks must not run while soft timer is pending")
	}

	// At +11s the continuous breach exceeds the 10s grace: soft cycle runs.
	result, err := manager.RunAt(context.Background(), testBaseTime.Add(11*time.Second), snapshot, pods)
	if err != nil {
		t.Fatal(err)
	}
	if len(result.Plans) != 1 || result.Plans[0].Trigger != ev.TriggerSoft {
		t.Fatalf("expected one soft plan, got %+v", result.Plans)
	}
	if len(evictor.calls) != 1 {
		t.Fatalf("expected one eviction, got %d", len(evictor.calls))
	}
	if evictor.calls[0].UID != "soft-big" || evictor.calls[0].GraceSeconds != 60 {
		t.Fatalf("soft eviction call = %+v, want soft-big grace 60", evictor.calls[0])
	}
}

// TestManagerHealthySnapshotNoCycle ensures healthy signals trigger no GC or
// eviction and conditions settle to False.
func TestManagerHealthySnapshotNoCycle(t *testing.T) {
	cfg := cfgWithReclaim("10Gi", "0", 0)
	gc := newRecordingGC(map[ev.Signal]int64{})
	evictor := &recordingEvictor{}
	manager := ev.MustNewManager(cfg, ev.WithGCFunc(gc.gc), ev.WithEvictor(evictor.evict))

	snapshot := ev.NodeSnapshot{Signals: map[ev.Signal]ev.SignalObservation{
		ev.SignalNodeFSAvailable: {Available: gi(100)},
	}}
	result, err := manager.RunAt(context.Background(), testBaseTime, snapshot, nil)
	if err != nil {
		t.Fatal(err)
	}
	if len(result.Plans) != 0 {
		t.Fatalf("healthy snapshot produced plans: %+v", result.Plans)
	}
	if len(gc.calls) != 0 || len(evictor.calls) != 0 {
		t.Fatal("no hooks should run on healthy snapshot")
	}
	if manager.Engine().ConditionStatus(ev.ConditionDiskPressure) != ev.ConditionFalse {
		t.Fatal("DiskPressure should be False for healthy nodefs")
	}
}

// TestManagerGCErrorStillEvicts verifies a failing GC pass is recorded but the
// pipeline proceeds to ranked pod eviction.
func TestManagerGCErrorStillEvicts(t *testing.T) {
	cfg := cfgWithReclaim("10Gi", "0", 0)
	gc := newRecordingGC(map[ev.Signal]int64{ev.SignalNodeFSAvailable: 0})
	gc.errFor[ev.SignalNodeFSAvailable] = errors.New("container GC failed")
	evictor := &recordingEvictor{}
	manager := ev.MustNewManager(cfg, ev.WithGCFunc(gc.gc), ev.WithEvictor(evictor.evict))

	snapshot := ev.NodeSnapshot{Signals: map[ev.Signal]ev.SignalObservation{
		ev.SignalNodeFSAvailable: {Available: gi(1)},
	}}
	pods := []*ev.Pod{newPod("p1", 0).container(ev.ContainerUsage{WritableLayerBytes: gi(20)}).build()}
	result, err := manager.RunAt(context.Background(), testBaseTime, snapshot, pods)
	if err != nil {
		t.Fatal(err)
	}
	if len(result.Plans) != 1 || result.Plans[0].GCError == nil {
		t.Fatalf("GC error should be recorded in plan: %+v", result.Plans)
	}
	if len(evictor.calls) != 1 || evictor.calls[0].UID != "p1" {
		t.Fatalf("eviction should proceed after GC error, calls=%+v", evictor.calls)
	}
}

// fakeRuntimeGC implements ev.ContainerImageGC for adapter routing tests.
type fakeRuntimeGC struct {
	containerCalls []ev.Signal
	imageCalls     []ev.Signal
}

func (g *fakeRuntimeGC) CollectContainers(_ context.Context, signal ev.Signal) (int64, error) {
	g.containerCalls = append(g.containerCalls, signal)
	return mi(5), nil
}

func (g *fakeRuntimeGC) CollectImages(_ context.Context, signal ev.Signal) (int64, error) {
	g.imageCalls = append(g.imageCalls, signal)
	return gi(7), nil
}

func TestAdaptGCRoutesSignals(t *testing.T) {
	runtimeGC := &fakeRuntimeGC{}
	gc := ev.AdaptGC(runtimeGC)
	ctx := context.Background()

	freed, err := gc(ctx, ev.SignalNodeFSAvailable)
	if err != nil || freed != mi(5) {
		t.Fatalf("nodefs GC = %d, %v", freed, err)
	}
	freed, err = gc(ctx, ev.SignalNodeFSInodesFree)
	if err != nil || freed != mi(5) {
		t.Fatalf("inodes GC = %d, %v", freed, err)
	}
	freed, err = gc(ctx, ev.SignalImageFSAvailable)
	if err != nil || freed != gi(7) {
		t.Fatalf("imagefs GC = %d, %v", freed, err)
	}
	if _, err := gc(ctx, ev.SignalMemoryAvailable); err == nil {
		t.Fatal("GC adapter should reject non-disk signals")
	}
	requireStringSlice(t, signalStrings(runtimeGC.containerCalls),
		[]string{string(ev.SignalNodeFSAvailable), string(ev.SignalNodeFSInodesFree)}, "container GC routing")
	requireStringSlice(t, signalStrings(runtimeGC.imageCalls),
		[]string{string(ev.SignalImageFSAvailable)}, "image GC routing")
}

func signalStrings(signals []ev.Signal) []string {
	out := make([]string, len(signals))
	for i, signal := range signals {
		out[i] = string(signal)
	}
	return out
}

// TestManagerMultipleActiveSignalsOrdering checks hard signals are processed
// before soft ones and each gets its own plan.
func TestManagerMultipleActiveSignalsOrdering(t *testing.T) {
	cfg := ev.Config{
		HardThresholds: map[ev.Signal]ev.Threshold{
			ev.SignalMemoryAvailable: ev.MustParseThreshold("500Mi"),
			ev.SignalNodeFSAvailable: ev.MustParseThreshold("10Gi"),
			ev.SignalPIDAvailable:    ev.MustParseThreshold("100"),
		},
		SoftThresholds: map[ev.Signal]ev.Threshold{
			ev.SignalImageFSAvailable: ev.MustParseThreshold("10Gi"),
		},
		SoftGracePeriods: map[ev.Signal]time.Duration{
			ev.SignalImageFSAvailable: time.Second,
		},
		MinimumReclaim:           map[ev.Signal]ev.Threshold{},
		PressureTransitionPeriod: 0,
	}
	manager := ev.MustNewManager(cfg)

	t0 := testBaseTime
	// First tick starts the soft imagefs timer.
	snap1 := ev.NodeSnapshot{Signals: map[ev.Signal]ev.SignalObservation{
		ev.SignalMemoryAvailable:  {Available: mi(400)},
		ev.SignalNodeFSAvailable:  {Available: gi(1)},
		ev.SignalPIDAvailable:     {Available: 10},
		ev.SignalImageFSAvailable: {Available: gi(1)},
	}}
	result, err := manager.RunAt(context.Background(), t0, snap1, nil)
	if err != nil {
		t.Fatal(err)
	}
	if len(result.Plans) != 3 {
		t.Fatalf("first tick plans = %d, want 3 hard signals", len(result.Plans))
	}

	// Second tick after grace: four active signals; hard-first ordering.
	result, err = manager.RunAt(context.Background(), t0.Add(2*time.Second), snap1, nil)
	if err != nil {
		t.Fatal(err)
	}
	if len(result.Plans) != 4 {
		t.Fatalf("second tick plans = %d, want 4", len(result.Plans))
	}
	gotSignals := make([]string, len(result.Plans))
	for i, plan := range result.Plans {
		gotSignals[i] = string(plan.Signal)
	}
	wantOrder := []string{
		string(ev.SignalMemoryAvailable),  // hard, canonical index 0
		string(ev.SignalNodeFSAvailable),  // hard, index 1
		string(ev.SignalPIDAvailable),     // hard, index 4
		string(ev.SignalImageFSAvailable), // soft
	}
	requireStringSlice(t, gotSignals, wantOrder, "multi-signal cycle order")
}
