package pfc

import (
	"strings"
	"testing"
)

func TestETSRejectsInvalidBandwidthPlan(t *testing.T) {
	tests := []struct {
		name string
		cfg  ETSConfig
		want string
	}{
		{
			name: "under-allocated",
			cfg:  ETSConfig{BandwidthGroup: []ClassShare{{Class: 0, Percent: 40}, {Class: 1, Percent: 59}}},
			want: "sum to 99",
		},
		{
			name: "over-allocated",
			cfg:  ETSConfig{BandwidthGroup: []ClassShare{{Class: 0, Percent: 40}, {Class: 1, Percent: 61}}},
			want: "exceeds 100",
		},
		{
			name: "duplicate",
			cfg:  ETSConfig{BandwidthGroup: []ClassShare{{Class: 0, Percent: 50}, {Class: 0, Percent: 50}}},
			want: "appears twice",
		},
		{
			name: "strict-overlap",
			cfg: ETSConfig{
				StrictPriority: []int{3},
				BandwidthGroup: []ClassShare{{Class: 3, Percent: 100}},
			},
			want: "both strict and weighted",
		},
		{
			name: "zero-share",
			cfg:  ETSConfig{BandwidthGroup: []ClassShare{{Class: 0, Percent: 0}, {Class: 1, Percent: 100}}},
			want: "zero bandwidth",
		},
	}
	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			_, err := NewETS(tt.cfg)
			if err == nil {
				t.Fatal("invalid ETS config accepted")
			}
			if !strings.Contains(err.Error(), tt.want) {
				t.Fatalf("error = %q, want substring %q", err, tt.want)
			}
		})
	}
}

func TestETSWeightedDRRConvergesExactly(t *testing.T) {
	cfg := ETSConfig{
		BandwidthGroup: []ClassShare{
			{Class: 0, Percent: 10},
			{Class: 1, Percent: 20},
			{Class: 2, Percent: 30},
			{Class: 3, Percent: 40},
		},
		QuantumUnitBytes: 1000,
	}
	e, err := NewETS(cfg)
	if err != nil {
		t.Fatalf("NewETS: %v", err)
	}
	var states [PFCClassCount]QueueState
	for _, tc := range []int{0, 1, 2, 3} {
		states[tc] = QueueState{Backlogged: true, HeadBytes: 1000}
	}
	var counts [PFCClassCount]int
	const packets = 1000 // ten complete DRR rounds
	for i := 0; i < packets; i++ {
		sel, ok := e.Next(states)
		if !ok {
			t.Fatalf("scheduler stopped at packet %d", i)
		}
		counts[sel.Class]++
	}
	want := [PFCClassCount]int{100, 200, 300, 400}
	for tc := 0; tc < PFCClassCount; tc++ {
		if counts[tc] != want[tc] {
			t.Fatalf("class %d packets = %d, want %d (all=%v)", tc, counts[tc], want[tc], counts)
		}
	}
}

func TestETSStrictPriorityAndPauseIsolation(t *testing.T) {
	cfg := ETSConfig{
		StrictPriority: []int{7},
		BandwidthGroup: []ClassShare{
			{Class: 2, Percent: 40},
			{Class: 3, Percent: 60},
		},
	}
	e, err := NewETS(cfg)
	if err != nil {
		t.Fatalf("NewETS: %v", err)
	}
	var states [PFCClassCount]QueueState
	states[7] = QueueState{Backlogged: true, HeadBytes: 1000}
	states[2] = QueueState{Backlogged: true, HeadBytes: 1000}
	states[3] = QueueState{Backlogged: true, HeadBytes: 1000}

	sel, ok := e.Next(states)
	if !ok || sel.Class != 7 {
		t.Fatalf("strict selection = %+v ok=%v, want class 7", sel, ok)
	}
	// A paused strict queue must not block the weighted group.
	states[7].Paused = true
	sel, ok = e.Next(states)
	if !ok || sel.Class == 7 {
		t.Fatalf("paused strict selection = %+v ok=%v", sel, ok)
	}
	if sel.Class != 2 && sel.Class != 3 {
		t.Fatalf("selected class %d outside weighted group", sel.Class)
	}
}

func TestETSProgressWithSmallQuantum(t *testing.T) {
	cfg := ETSConfig{
		BandwidthGroup: []ClassShare{
			{Class: 0, Percent: 1},
			{Class: 1, Percent: 99},
		},
		QuantumUnitBytes: 1,
	}
	e, err := NewETS(cfg)
	if err != nil {
		t.Fatalf("NewETS: %v", err)
	}
	var states [PFCClassCount]QueueState
	states[0] = QueueState{Backlogged: true, HeadBytes: 1500}
	states[1] = QueueState{Backlogged: true, HeadBytes: 1500}
	sel, ok := e.Next(states)
	if !ok {
		t.Fatal("scheduler made no progress with a tiny quantum")
	}
	if sel.Bytes != 1500 {
		t.Fatalf("selected size = %d", sel.Bytes)
	}
}
