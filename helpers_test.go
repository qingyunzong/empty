package eviction_test

import (
	"context"
	"testing"
	"time"

	ev "prescreen.local/ps-2855dd9a1a"
)

const (
	testMi = int64(1024 * 1024)
	testGi = int64(1024 * 1024 * 1024)
)

func mi(n int64) int64 { return n * testMi }
func gi(n int64) int64 { return n * testGi }

var testBaseTime = time.Unix(1700000000, 0).UTC()

func memSnapshot(available int64) ev.NodeSnapshot {
	return ev.Observation(ev.SignalMemoryAvailable, available, 0)
}

func diskSnapshot(nodefsAvailable, nodefsInodes, imagefsAvailable int64) ev.NodeSnapshot {
	return ev.NodeSnapshot{Signals: map[ev.Signal]ev.SignalObservation{
		ev.SignalNodeFSAvailable:  {Available: nodefsAvailable, Capacity: 0},
		ev.SignalNodeFSInodesFree: {Available: nodefsInodes, Capacity: 0},
		ev.SignalImageFSAvailable: {Available: imagefsAvailable, Capacity: 0},
		ev.SignalMemoryAvailable:  {Available: gi(100), Capacity: 0},
		ev.SignalPIDAvailable:     {Available: 100000, Capacity: 0},
	}}
}

// podBuilder is a small fluent builder for ev.Pod test fixtures.
type podBuilder struct {
	pod ev.Pod
}

func newPod(uid string, priority int32) *podBuilder {
	return &podBuilder{pod: ev.Pod{UID: uid, Namespace: "test-ns", Name: uid, Priority: priority, Phase: ev.PhaseRunning}}
}

func (b *podBuilder) named(namespace, name string) *podBuilder {
	b.pod.Namespace = namespace
	b.pod.Name = name
	return b
}

func (b *podBuilder) QoS(q ev.QoSClass) *podBuilder {
	b.pod.QoS = q
	return b
}

func (b *podBuilder) Static() *podBuilder {
	b.pod.Static = true
	return b
}

func (b *podBuilder) Critical() *podBuilder {
	b.pod.Critical = true
	return b
}

func (b *podBuilder) Deleting() *podBuilder {
	b.pod.Deleting = true
	return b
}

func (b *podBuilder) Phase(phase ev.PodPhase) *podBuilder {
	b.pod.Phase = phase
	return b
}

func (b *podBuilder) graceSeconds(seconds int64) *podBuilder {
	b.pod.TerminationGracePeriodSeconds = &seconds
	return b
}

func (b *podBuilder) container(c ev.ContainerUsage) *podBuilder {
	b.pod.Containers = append(b.pod.Containers, c)
	return b
}

func (b *podBuilder) memContainer(request, usage int64) *podBuilder {
	return b.container(ev.ContainerUsage{
		Name:               "app",
		MemoryRequestBytes: request,
		MemoryUsageBytes:   usage,
	})
}

func (b *podBuilder) volume(v ev.VolumeUsage) *podBuilder {
	b.pod.Volumes = append(b.pod.Volumes, v)
	return b
}

func (b *podBuilder) build() *ev.Pod {
	pod := b.pod
	return &pod
}

// recordingGC is a GCFunc fake that records signal calls and returns a fixed
// per-signal reclaim result.
type recordingGC struct {
	calls  []ev.Signal
	freed  map[ev.Signal]int64
	errFor map[ev.Signal]error
}

func newRecordingGC(freed map[ev.Signal]int64) *recordingGC {
	return &recordingGC{freed: freed, errFor: map[ev.Signal]error{}}
}

func (g *recordingGC) gc(_ context.Context, signal ev.Signal) (int64, error) {
	g.calls = append(g.calls, signal)
	if err := g.errFor[signal]; err != nil {
		return 0, err
	}
	return g.freed[signal], nil
}

type evictCall struct {
	UID          string
	GraceSeconds int64
}

// recordingEvictor records eviction calls in order.
type recordingEvictor struct {
	calls []evictCall
}

func (e *recordingEvictor) evict(_ context.Context, pod *ev.Pod, grace int64) error {
	e.calls = append(e.calls, evictCall{UID: pod.UID, GraceSeconds: grace})
	return nil
}

func requireStringSlice(t *testing.T, got []string, want []string, label string) {
	t.Helper()
	if len(got) != len(want) {
		t.Fatalf("%s: length mismatch: got %v want %v", label, got, want)
	}
	for i := range want {
		if got[i] != want[i] {
			t.Fatalf("%s: at index %d got %q want %q (full got=%v want=%v)", label, i, got[i], want[i], got, want)
		}
	}
}

func rankedUIDs(result ev.RankResult) []string {
	uids := make([]string, 0, len(result.Candidates))
	for _, ranked := range result.Candidates {
		uids = append(uids, ranked.Pod.UID)
	}
	return uids
}
