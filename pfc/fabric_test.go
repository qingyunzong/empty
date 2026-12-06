package pfc

import (
	"testing"
	"time"
)

func newTestFabric(t *testing.T) *Fabric {
	t.Helper()
	f, err := NewFabric(FabricConfig{
		LinkRateBitsPerSec: 8_000_000_000,
		LinkDelay:          time.Microsecond,
		PFCDelay:           time.Microsecond,
		RecordEvents:       true,
	})
	if err != nil {
		t.Fatalf("NewFabric: %v", err)
	}
	return f
}

func addTestPort(t *testing.T, f *Fabric, cfg PortConfig) *Port {
	t.Helper()
	p, err := f.AddPort(cfg)
	if err != nil {
		t.Fatalf("AddPort(%d): %v", cfg.ID, err)
	}
	return p
}

func TestSinglePriorityBackpressureZeroLossAndIsolation(t *testing.T) {
	f := newTestFabric(t)

	port0Buffers := UniformBufferConfig(200_000)
	port1Buffers := UniformBufferConfig(400_000)
	port1Buffers[7] = BufferConfig{
		DepthBytes:      8_000,
		XOFFBytes:       3_000,
		XONBytes:        1_000,
		HeadroomBytes:   8_000,
		PauseQuanta:     200, // 12.8 us at 8 Gb/s
		RefreshInterval: 5 * time.Microsecond,
	}

	ets := ETSConfig{
		BandwidthGroup: []ClassShare{
			{Class: 3, Percent: 50},
			{Class: 7, Percent: 50},
		},
		QuantumUnitBytes: 1000,
	}
	watchdog := WatchdogConfig{Enabled: false}

	port0 := addTestPort(t, f, PortConfig{
		ID:       0,
		Buffers:  port0Buffers,
		Watchdog: watchdog,
		ETS:      ets,
	})
	port1 := addTestPort(t, f, PortConfig{
		ID:                   1,
		Buffers:              port1Buffers,
		Watchdog:             watchdog,
		ETS:                  ets,
		EgressRateBitsPerSec: 2_000_000_000, // slow sink creates backpressure
	})
	if err := f.Connect(0, 1); err != nil {
		t.Fatalf("Connect(0,1): %v", err)
	}
	if err := f.Connect(1, -1); err != nil {
		t.Fatalf("Connect(1,-1): %v", err)
	}

	const packets = 40
	if err := f.Inject(TrafficConfig{
		Port: 0, Class: 7, Packets: packets, Bytes: 1000, TTL: 2,
		Start: 0, Interval: 0,
	}); err != nil {
		t.Fatalf("inject class 7: %v", err)
	}
	if err := f.Inject(TrafficConfig{
		Port: 0, Class: 3, Packets: packets, Bytes: 1000, TTL: 2,
		Start: 0, Interval: 0,
	}); err != nil {
		t.Fatalf("inject class 3: %v", err)
	}

	f.RunUntil(5 * time.Millisecond)

	s0 := port0.Stats()
	s1 := port1.Stats()
	if got := f.TotalDrops(); got != 0 {
		t.Fatalf("total drops = %d, want zero loss", got)
	}
	if got := s1.Delivered[7]; got != packets {
		t.Fatalf("class 7 delivered = %d, want %d", got, packets)
	}
	if got := s1.Delivered[3]; got != packets {
		t.Fatalf("class 3 delivered = %d, want %d", got, packets)
	}
	if s0.TxWhileOtherPaused[3] == 0 {
		t.Fatal("class 3 never transmitted while class 7 was paused")
	}
	if s1.PFCXOFF[7] == 0 || s1.PFCXON[7] == 0 {
		t.Fatalf("missing PFC cycle: xoff=%d xon=%d", s1.PFCXOFF[7], s1.PFCXON[7])
	}
	if s1.PFCRefresh[7] == 0 {
		t.Fatal("XOFF refresh never occurred")
	}
	if s0.PauseReceived[7] == 0 {
		t.Fatal("upstream port never received class 7 PAUSE")
	}
	if s1.PFCXOFF[3] != 0 || s0.PauseReceived[3] != 0 {
		t.Fatalf("class 3 was unexpectedly paused: xoff=%d received=%d",
			s1.PFCXOFF[3], s0.PauseReceived[3])
	}
	if got := port1.Buffer(7).Peak(); got > port1Buffers[7].DepthBytes+port1Buffers[7].HeadroomBytes {
		t.Fatalf("class 7 peak %d exceeded admission capacity", got)
	}

	refreshSeen := false
	pauseActive := false
	expiredBeforeXON := false
	for _, ev := range f.Events() {
		if ev.Class != 7 {
			continue
		}
		if ev.Port == 1 && ev.Kind == EventPFCRefresh {
			refreshSeen = true
		}
		if ev.Port != 0 {
			continue
		}
		switch ev.Kind {
		case EventPauseApplied:
			pauseActive = true
		case EventPauseReleased:
			pauseActive = false
		case EventPauseExpired:
			if pauseActive {
				expiredBeforeXON = true
			}
		}
	}
	if !refreshSeen {
		t.Fatal("no class 7 refresh frame was observed")
	}
	if expiredBeforeXON {
		t.Fatal("class 7 pause timer expired before an explicit XON")
	}
}

func TestPFCRingDeadlockWatchdogBreaksCycle(t *testing.T) {
	f := newTestFabric(t)
	const ports = 4

	buffers := UniformBufferConfig(50_000)
	buffers[7] = BufferConfig{
		DepthBytes:      10_000,
		XOFFBytes:       4_000,
		XONBytes:        1_000,
		HeadroomBytes:   2_000,
		PauseQuanta:     65535, // 4.19 ms at 8 Gb/s, longer than detection
		RefreshInterval: time.Millisecond,
	}
	ets := ETSConfig{StrictPriority: []int{7}}
	watchdog := WatchdogConfig{
		Enabled:       true,
		DetectionTime: 100 * time.Microsecond,
		RecoveryTime:  200 * time.Microsecond,
	}
	for i := 0; i < ports; i++ {
		addTestPort(t, f, PortConfig{
			ID:       i,
			Buffers:  buffers,
			Watchdog: watchdog,
			ETS:      ets,
		})
	}
	for i := 0; i < ports; i++ {
		if err := f.Connect(i, (i+1)%ports); err != nil {
			t.Fatalf("Connect(%d,%d): %v", i, (i+1)%ports, err)
		}
	}

	const packets = 200
	for i := 0; i < ports; i++ {
		if err := f.Inject(TrafficConfig{
			Port: i, Class: 7, Packets: packets, Bytes: 1000, TTL: 8,
			Start: 0, Interval: 2 * time.Microsecond,
		}); err != nil {
			t.Fatalf("inject port %d: %v", i, err)
		}
	}

	f.RunUntil(15 * time.Millisecond)

	triggeredPorts := 0
	var totalWatchdogDrops uint64
	for i := 0; i < ports; i++ {
		p := f.Port(i)
		ws := p.WatchdogStats()
		if ws.Triggers > 0 {
			triggeredPorts++
		}
		totalWatchdogDrops += ws.Drops
		if got := p.Occupancy(7); got != 0 {
			t.Fatalf("port %d class 7 occupancy = %d after drain", i, got)
		}
	}
	if triggeredPorts != ports {
		t.Fatalf("watchdog triggered on %d/%d ring ports, want all", triggeredPorts, ports)
	}
	if f.TotalDelivered() == 0 {
		t.Fatal("ring never delivered any packet after recovery")
	}
	if totalWatchdogDrops == 0 {
		t.Fatal("watchdog recovery reported no drops")
	}

	// Reconstruct pause state from the event log. At some instant before any
	// watchdog trigger, every ring port must be paused: that is the PFC cycle.
	paused := make(map[int]bool, ports)
	deadlockObserved := false
	triggerSeen := false
	for _, ev := range f.Events() {
		switch ev.Kind {
		case EventPauseApplied:
			if ev.Class == 7 && ev.Quanta > 0 {
				paused[ev.Port] = true
			}
		case EventPauseReleased, EventPauseExpired, EventWatchdogTriggered:
			if ev.Class == 7 {
				paused[ev.Port] = false
			}
		}
		if ev.Kind == EventWatchdogTriggered {
			triggerSeen = true
		}
		if !triggerSeen && len(paused) == ports {
			all := true
			for i := 0; i < ports; i++ {
				if !paused[i] {
					all = false
					break
				}
			}
			if all {
				deadlockObserved = true
			}
		}
	}
	if !deadlockObserved {
		t.Fatal("event log never showed all four ring ports simultaneously paused")
	}
}
