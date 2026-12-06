package eviction_test

import (
	"testing"

	ev "prescreen.local/ps-2855dd9a1a"
)

// TestMemoryRankingMixedQoSPriorityExcess verifies the exact Kubelet layered
// order: exceed-request flag first, then lower Priority, then larger
// usage-above-request. Static/critical system pods are exempt even when they
// would otherwise consume the most.
func TestMemoryRankingMixedQoSPriorityExcess(t *testing.T) {
	pods := []*ev.Pod{
		// Exempt critical system pod at system-cluster-critical priority with
		// enormous memory usage; it must never be a candidate.
		newPod("crit-node", ev.SystemNodeCriticalPriority).
			container(ev.ContainerUsage{Name: "sys", MemoryRequestBytes: gi(10), MemoryLimitBytes: gi(10), MemoryUsageBytes: gi(10)}).
			build(),
		// Exempt static pod with zero request and huge usage (would be first).
		newPod("static-kube", 0).Static().
			memContainer(0, gi(9)).
			build(),
		// BestEffort, priority 0, big excess.
		newPod("be-p0-big", 0).memContainer(0, mi(800)).build(),
		// BestEffort, priority 0, small excess: same priority as above, loses
		// on excess.
		newPod("be-p0-small", 0).memContainer(0, mi(100)).build(),
		// Burstable over request, priority 5, excess 500Mi. Lower priority
		// than the p10 pod but higher priority value than p0 pods, so the p0
		// BestEffort pair stays ahead despite smaller excess.
		newPod("burst-p5-over", 5).memContainer(mi(200), mi(700)).build(),
		// Burstable over request, priority 10, excess 400Mi.
		newPod("burst-p10-over", 10).memContainer(mi(500), mi(900)).build(),
		// Usage exactly equals request: strict greater-than means NOT exceeding.
		newPod("equal-req-p0", 0).memContainer(mi(300), mi(300)).build(),
		// Within request, priority 0, excess -50Mi (closest to request).
		newPod("burst-p0-near", 0).memContainer(mi(1000), mi(950)).build(),
		// Within request, priority 0, excess -600Mi.
		newPod("burst-p0-within", 0).memContainer(mi(1000), mi(400)).build(),
		// Guaranteed (request==limit), priority 100, within request. The
		// priority layer puts it after every p0 within-request pod even though
		// its relative slack is smaller.
		newPod("guar-p100-within", 100).
			container(ev.ContainerUsage{Name: "g", MemoryRequestBytes: mi(1000), MemoryLimitBytes: mi(1000), MemoryUsageBytes: mi(800)}).
			build(),
	}

	result := ev.RankResultFor(ev.SignalMemoryAvailable, pods)
	wantOrder := []string{
		"be-p0-big",        // exceed, prio 0, excess +800Mi
		"be-p0-small",      // exceed, prio 0, excess +100Mi
		"burst-p5-over",    // exceed, prio 5, excess +500Mi
		"burst-p10-over",   // exceed, prio 10, excess +400Mi
		"equal-req-p0",     // within, prio 0, excess 0
		"burst-p0-near",    // within, prio 0, excess -50Mi
		"burst-p0-within",  // within, prio 0, excess -600Mi
		"guar-p100-within", // within, prio 100, excess -200Mi
	}
	requireStringSlice(t, rankedUIDs(result), wantOrder, "memory eviction order")

	// Rank indices are contiguous and match positions.
	for index, ranked := range result.Candidates {
		if ranked.Rank != index {
			t.Fatalf("ranked %s has Rank %d at index %d", ranked.Pod.UID, ranked.Rank, index)
		}
		if index < 4 && !ranked.ExceedsMemoryRequest {
			t.Fatalf("candidate at %d (%s) should be in the exceeds-request group", index, ranked.Pod.UID)
		}
		if index >= 4 && ranked.ExceedsMemoryRequest {
			t.Fatalf("candidate at %d (%s) should be in the within-request group", index, ranked.Pod.UID)
		}
	}

	// Exempt pods are reported with precise reasons.
	exemptReasons := map[string]ev.ExemptionReason{}
	for _, exempt := range result.Exempt {
		exemptReasons[exempt.Pod.UID] = exempt.Reason
	}
	if exemptReasons["crit-node"] != ev.ExemptCritical {
		t.Fatalf("crit-node reason = %q, want %q", exemptReasons["crit-node"], ev.ExemptCritical)
	}
	if exemptReasons["static-kube"] != ev.ExemptStatic {
		t.Fatalf("static-kube reason = %q, want %q", exemptReasons["static-kube"], ev.ExemptStatic)
	}

	// QoS derivation matches the expected classes even though QoS is not a
	// comparator key.
	qosWant := map[string]ev.QoSClass{
		"be-p0-big":        ev.QoSBestEffort,
		"be-p0-small":      ev.QoSBestEffort,
		"burst-p5-over":    ev.QoSBurstable,
		"burst-p10-over":   ev.QoSBurstable,
		"equal-req-p0":     ev.QoSBurstable,
		"burst-p0-near":    ev.QoSBurstable,
		"burst-p0-within":  ev.QoSBurstable,
		"guar-p100-within": ev.QoSGuaranteed,
	}
	for _, pod := range pods {
		if want, ok := qosWant[pod.UID]; ok {
			if got := pod.EffectiveQoS(); got != want {
				t.Fatalf("QoS of %s = %s, want %s", pod.UID, got, want)
			}
		}
	}

	// EvictionOrder is a convenience view with the same sequence.
	order := ev.EvictionOrder(ev.SignalMemoryAvailable, pods)
	gotNames := make([]string, len(order))
	for i, pod := range order {
		gotNames[i] = pod.UID
	}
	requireStringSlice(t, gotNames, wantOrder, "EvictionOrder")
}

// TestMemoryPriorityDominatesExcessAcrossGroups is a focused check that a
// high-priority pod exceeding its request still ranks before a low-priority
// pod within its request, and that priority ordering inside the exceed group
// beats excess magnitude.
func TestMemoryPriorityDominatesExcessAcrossGroups(t *testing.T) {
	pods := []*ev.Pod{
		newPod("low-within", 0).memContainer(mi(1000), mi(10)).build(),
		newPod("high-over-huge", 1000).memContainer(mi(100), gi(5)).build(),
		newPod("mid-over-small", 50).memContainer(mi(100), mi(101)).build(),
	}
	got := rankedUIDs(ev.RankResultFor(ev.SignalMemoryAvailable, pods))
	want := []string{"mid-over-small", "high-over-huge", "low-within"}
	requireStringSlice(t, got, want, "priority layering")
}

// TestMultiContainerAggregation verifies whole-pod sums and that aggregated
// excess drives ties.
func TestMultiContainerAggregation(t *testing.T) {
	multi := newPod("multi-container", 0).
		container(ev.ContainerUsage{Name: "app", MemoryRequestBytes: mi(300), MemoryUsageBytes: mi(600)}).
		container(ev.ContainerUsage{Name: "sidecar", MemoryRequestBytes: mi(300), MemoryUsageBytes: mi(400)}).
		build()
	metrics := multi.Metrics()
	if metrics.MemoryRequest != mi(600) || metrics.MemoryUsage != mi(1000) || metrics.MemoryExcess != mi(400) {
		t.Fatalf("aggregated memory metrics wrong: %+v", metrics)
	}
	if multi.EffectiveQoS() != ev.QoSBurstable {
		t.Fatalf("multi-container QoS = %s", multi.EffectiveQoS())
	}

	single := newPod("single-over", 0).memContainer(mi(500), mi(900)).build()
	// Same priority and same excess (+400Mi); raw usage breaks the tie with
	// the multi-container pod (1000Mi > 900Mi).
	got := rankedUIDs(ev.RankResultFor(ev.SignalMemoryAvailable, []*ev.Pod{single, multi}))
	requireStringSlice(t, got, []string{"multi-container", "single-over"}, "aggregated tie-break")
}

// TestPodMetricsDiskAggregation checks writable layer, logs, emptyDir and
// local volumes are summed into the nodefs metric and split correctly for
// imagefs.
func TestPodMetricsDiskAggregation(t *testing.T) {
	pod := newPod("disk-heavy", 0).
		container(ev.ContainerUsage{
			Name: "c1", WritableLayerBytes: gi(1), LogsBytes: mi(100), InodesUsed: 10, PIDs: 20,
		}).
		container(ev.ContainerUsage{
			Name: "c2", WritableLayerBytes: mi(500), LogsBytes: mi(50), InodesUsed: 5, PIDs: 10,
		}).
		volume(ev.VolumeUsage{Name: "scratch", EmptyDirBytes: gi(2)}).
		volume(ev.VolumeUsage{Name: "data", LocalBytes: gi(3)}).
		build()

	m := pod.Metrics()
	if m.ImageFSUsage != mi(1524) { // 1Gi + 500Mi
		t.Fatalf("ImageFSUsage = %d, want 1524Mi", m.ImageFSUsage)
	}
	if m.LogsUsage != mi(150) {
		t.Fatalf("LogsUsage = %d, want 150Mi", m.LogsUsage)
	}
	if m.EmptyDirUsage != gi(2) || m.LocalVolumeUsage != gi(3) {
		t.Fatalf("volume metrics wrong: emptyDir=%d local=%d", m.EmptyDirUsage, m.LocalVolumeUsage)
	}
	wantNodeFS := mi(1524) + mi(150) + gi(2) + gi(3)
	if m.NodeFSUsage != wantNodeFS {
		t.Fatalf("NodeFSUsage = %d, want %d", m.NodeFSUsage, wantNodeFS)
	}
	if m.InodesUsed != 15 || m.PIDs != 30 {
		t.Fatalf("inodes=%d pids=%d, want 15/30", m.InodesUsed, m.PIDs)
	}
}

// TestNodeFSRanking sorts by writable+logs+emptyDir+local consumption desc and
// excludes critical pods regardless of size.
func TestNodeFSRanking(t *testing.T) {
	pods := []*ev.Pod{
		newPod("nodefs-a", 100).
			container(ev.ContainerUsage{Name: "c", WritableLayerBytes: gi(1), LogsBytes: gi(1)}).
			volume(ev.VolumeUsage{Name: "e", EmptyDirBytes: gi(2)}).
			build(), // 4Gi total
		newPod("nodefs-b", 0).
			volume(ev.VolumeUsage{Name: "e", EmptyDirBytes: gi(3)}).
			build(), // 3Gi
		newPod("nodefs-c", 0).
			container(ev.ContainerUsage{Name: "c", WritableLayerBytes: mi(500)}).
			build(), // 500Mi
		newPod("nodefs-critical", 0).Critical().
			volume(ev.VolumeUsage{Name: "e", EmptyDirBytes: gi(100)}).
			build(),
	}
	result := ev.RankResultFor(ev.SignalNodeFSAvailable, pods)
	requireStringSlice(t, rankedUIDs(result), []string{"nodefs-a", "nodefs-b", "nodefs-c"}, "nodefs order")
	if len(result.Exempt) != 1 || result.Exempt[0].Pod.UID != "nodefs-critical" {
		t.Fatalf("critical disk pod should be exempt: %+v", result.Exempt)
	}
	amount := ev.ReclaimAmountFor(ev.SignalNodeFSAvailable, result.Candidates[0].Metrics)
	if amount != gi(4) {
		t.Fatalf("top nodefs reclaim amount = %d, want 4Gi", amount)
	}
}

// TestImageFSRanking sorts by container writable layers only; emptyDir and
// logs on nodefs must not influence imagefs order.
func TestImageFSRanking(t *testing.T) {
	pods := []*ev.Pod{
		newPod("img-a", 0).
			container(ev.ContainerUsage{Name: "c", WritableLayerBytes: gi(2)}).
			volume(ev.VolumeUsage{Name: "big-empty", EmptyDirBytes: gi(10)}).
			build(),
		newPod("img-b", 0).
			container(ev.ContainerUsage{Name: "c", WritableLayerBytes: gi(3)}).
			volume(ev.VolumeUsage{Name: "small-empty", EmptyDirBytes: gi(1)}).
			build(),
	}
	got := rankedUIDs(ev.RankResultFor(ev.SignalImageFSAvailable, pods))
	requireStringSlice(t, got, []string{"img-b", "img-a"}, "imagefs writable-layer order")

	// For nodefs the same pods order the other way because img-a has 12Gi
	// nodefs consumption vs img-b's 4Gi.
	gotNodeFS := rankedUIDs(ev.RankResultFor(ev.SignalNodeFSAvailable, pods))
	requireStringSlice(t, gotNodeFS, []string{"img-a", "img-b"}, "nodefs order with volumes")
}

// TestInodesRanking sorts by consumed inodes desc with usage tie-breakers.
func TestInodesRanking(t *testing.T) {
	pods := []*ev.Pod{
		newPod("ino-a", 0).container(ev.ContainerUsage{InodesUsed: 1000}).build(),
		newPod("ino-tie-small", 0).
			container(ev.ContainerUsage{InodesUsed: 100, WritableLayerBytes: mi(1)}).
			build(),
		newPod("ino-b", 0).container(ev.ContainerUsage{InodesUsed: 500}).build(),
		newPod("ino-tie-big", 0).
			container(ev.ContainerUsage{InodesUsed: 100, WritableLayerBytes: gi(9)}).
			build(),
		newPod("ino-c", 0).container(ev.ContainerUsage{InodesUsed: 10}).build(),
	}
	got := rankedUIDs(ev.RankResultFor(ev.SignalNodeFSInodesFree, pods))
	requireStringSlice(t, got, []string{"ino-a", "ino-b", "ino-tie-big", "ino-tie-small", "ino-c"}, "inodes order")
}

// TestPIDRanking sorts by aggregated process count desc.
func TestPIDRanking(t *testing.T) {
	pods := []*ev.Pod{
		newPod("pid-a", 0).
			container(ev.ContainerUsage{PIDs: 300}).
			container(ev.ContainerUsage{PIDs: 200}).
			build(),
		newPod("pid-b", 0).container(ev.ContainerUsage{PIDs: 250}).build(),
		newPod("pid-c", 0).container(ev.ContainerUsage{PIDs: 10}).build(),
	}
	got := rankedUIDs(ev.RankResultFor(ev.SignalPIDAvailable, pods))
	requireStringSlice(t, got, []string{"pid-a", "pid-b", "pid-c"}, "pid order")
	if amount := ev.ReclaimAmountFor(ev.SignalPIDAvailable, ev.RankResultFor(ev.SignalPIDAvailable, pods).Candidates[0].Metrics); amount != 500 {
		t.Fatalf("top PID reclaim = %d, want 500", amount)
	}
}

// TestExemptionRules table-drives static/critical/inactive detection.
func TestExemptionRules(t *testing.T) {
	tests := []struct {
		name   string
		pod    *ev.Pod
		want   bool
		reason ev.ExemptionReason
	}{
		{"running normal", newPod("normal", 0).build(), true, ev.ExemptNone},
		{"static", newPod("static", 0).Static().build(), false, ev.ExemptStatic},
		{"explicit critical", newPod("crit", 0).Critical().build(), false, ev.ExemptCritical},
		{"cluster-critical priority", newPod("cc", ev.SystemClusterCriticalPriority).build(), false, ev.ExemptCritical},
		{"node-critical priority", newPod("nc", ev.SystemNodeCriticalPriority).build(), false, ev.ExemptCritical},
		{"deleting", newPod("del", 0).Deleting().build(), false, ev.ExemptInactive},
		{"succeeded", newPod("ok", 0).Phase(ev.PhaseSucceeded).build(), false, ev.ExemptInactive},
		{"failed", newPod("bad", 0).Phase(ev.PhaseFailed).build(), false, ev.ExemptInactive},
		{"pending is eligible", newPod("pend", 0).Phase(ev.PhasePending).build(), true, ev.ExemptNone},
	}
	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			eligible, reason := tc.pod.EvictionEligible()
			if eligible != tc.want || reason != tc.reason {
				t.Fatalf("EvictionEligible = (%v, %q), want (%v, %q)", eligible, reason, tc.want, tc.reason)
			}
		})
	}
}

// TestRankDoesNotMutateInput ensures ranking works on a copy.
func TestRankDoesNotMutateInput(t *testing.T) {
	pods := []*ev.Pod{
		newPod("first-input", 0).memContainer(0, mi(10)).build(),
		newPod("second-input", 0).memContainer(0, gi(1)).build(),
	}
	_ = ev.RankPods(ev.SignalMemoryAvailable, pods)
	if pods[0].UID != "first-input" || pods[1].UID != "second-input" {
		t.Fatal("RankPods mutated the input slice order")
	}
}

// TestGracePeriodRules verifies hard=0 and soft=min(pod, cap).
func TestGracePeriodRules(t *testing.T) {
	cases := []struct {
		podGrace int64
		maxCap   int64
		trigger  ev.TriggerKind
		want     int64
	}{
		{30, 60, ev.TriggerHard, 0},
		{300, 60, ev.TriggerHard, 0},
		{30, 60, ev.TriggerSoft, 30},
		{300, 60, ev.TriggerSoft, 60},
		{60, 60, ev.TriggerSoft, 60},
		{10, 60, ev.TriggerSoft, 10},
		{300, 0, ev.TriggerSoft, 300}, // cap disabled (Kubelet default 0)
		{30, 0, ev.TriggerSoft, 30},
	}
	for _, tc := range cases {
		got := ev.GracePeriodSeconds(tc.podGrace, tc.maxCap, tc.trigger)
		if got != tc.want {
			t.Fatalf("GracePeriod(pod=%d cap=%d trigger=%s) = %d, want %d",
				tc.podGrace, tc.maxCap, tc.trigger, got, tc.want)
		}
	}
}
