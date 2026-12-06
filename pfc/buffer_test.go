package pfc

import (
	"testing"
	"time"
)

func TestBufferWatermarksAndHeadroom(t *testing.T) {
	cfg := BufferConfig{
		DepthBytes:    1000,
		XOFFBytes:     700,
		XONBytes:      300,
		HeadroomBytes: 300,
		PauseQuanta:   100,
	}
	b, err := NewBuffer(cfg)
	if err != nil {
		t.Fatalf("NewBuffer: %v", err)
	}
	if action, ok := b.Enqueue(600); !ok || action != BufferNoAction {
		t.Fatalf("initial enqueue action=%v ok=%v", action, ok)
	}
	if action, ok := b.Enqueue(100); !ok || action != BufferXOFF {
		t.Fatalf("XOFF crossing action=%v ok=%v", action, ok)
	}
	if action, ok := b.Enqueue(100); !ok || action != BufferNoAction {
		t.Fatalf("post-XOFF enqueue action=%v ok=%v", action, ok)
	}
	if got := b.HeadroomUsed(); got != 0 {
		t.Fatalf("headroom used = %d, want 0 below nominal depth", got)
	}
	if action, ok := b.Enqueue(500); !ok || action != BufferNoAction {
		t.Fatalf("headroom enqueue action=%v ok=%v", action, ok)
	}
	if got := b.Occupancy(); got != 1300 {
		t.Fatalf("occupancy = %d, want 1300", got)
	}
	if got := b.HeadroomUsed(); got != 300 {
		t.Fatalf("headroom used = %d, want 300", got)
	}
	if _, ok := b.Enqueue(1); ok {
		t.Fatal("enqueue beyond depth+headroom was accepted")
	}
	if b.Drops() != 1 {
		t.Fatalf("drop bytes = %d, want 1", b.Drops())
	}
	if action := b.Dequeue(1000); action != BufferXON {
		t.Fatalf("dequeue to XON action=%v", action)
	}
	if b.XOFFActive() {
		t.Fatal("XOFF still active after XON")
	}
}

func TestBufferValidation(t *testing.T) {
	valid := DefaultBufferConfig(1000)
	if err := valid.Validate(); err != nil {
		t.Fatalf("default config invalid: %v", err)
	}
	tests := []BufferConfig{
		{DepthBytes: 0, XOFFBytes: 1, XONBytes: 0, PauseQuanta: 1},
		{DepthBytes: 10, XOFFBytes: 10, XONBytes: 10, PauseQuanta: 1},
		{DepthBytes: 10, XOFFBytes: 20, XONBytes: 5, PauseQuanta: 1},
		{DepthBytes: 10, XOFFBytes: 5, XONBytes: 5, PauseQuanta: 1},
		{DepthBytes: 10, XOFFBytes: 5, XONBytes: 1, HeadroomBytes: -1, PauseQuanta: 1},
		{DepthBytes: 10, XOFFBytes: 5, XONBytes: 1, PauseQuanta: 0},
	}
	for i, cfg := range tests {
		if err := cfg.Validate(); err == nil {
			t.Fatalf("invalid config %d accepted: %+v", i, cfg)
		}
	}
}

func TestPauseBankRefreshAndResume(t *testing.T) {
	bank, err := NewPauseBank(1_000_000_000)
	if err != nil {
		t.Fatalf("NewPauseBank: %v", err)
	}
	tr := bank.ApplyClass(2, 10, 0)
	if !tr.Active || !tr.Started {
		t.Fatalf("apply transition = %+v", tr)
	}
	if !bank.Paused(2, 100*time.Nanosecond) {
		t.Fatal("class should be paused")
	}
	// 10 quanta at 1 Gb/s = 5120 ns.
	if bank.Paused(2, 5120*time.Nanosecond) {
		t.Fatal("class should have resumed at deadline")
	}
	// A refresh before the deadline extends the timer.
	tr = bank.ApplyClass(2, 10, 4000*time.Nanosecond)
	if !tr.Active || tr.Started {
		t.Fatalf("refresh transition = %+v", tr)
	}
	if !bank.Paused(2, 6000*time.Nanosecond) {
		t.Fatal("refresh did not extend timer")
	}
	tr = bank.ApplyClass(2, 0, 7000*time.Nanosecond)
	if tr.Active || !tr.Ended {
		t.Fatalf("resume transition = %+v", tr)
	}
	if bank.Paused(2, 7000*time.Nanosecond) {
		t.Fatal("PauseTime=0 did not resume class")
	}
}

func TestPauseBankNewPauseReplacesTimer(t *testing.T) {
	bank, err := NewPauseBank(1_000_000_000)
	if err != nil {
		t.Fatalf("NewPauseBank: %v", err)
	}
	bank.ApplyClass(1, 10, 0) // deadline 5120 ns
	bank.ApplyClass(1, 1, 1000*time.Nanosecond)
	if bank.Paused(1, 5000*time.Nanosecond) {
		t.Fatal("new pause did not replace the existing deadline")
	}
	if got, ok := bank.Deadline(1); !ok || got != 1512*time.Nanosecond {
		t.Fatalf("deadline = %v (%v), want 1512 ns", got, ok)
	}
}

func TestWatchdogBreaksContinuousPause(t *testing.T) {
	cfg := WatchdogConfig{
		Enabled:       true,
		DetectionTime: 1000 * time.Nanosecond,
		RecoveryTime:  2000 * time.Nanosecond,
	}
	r, err := NewPauseReceiver(1_000_000_000, cfg)
	if err != nil {
		t.Fatalf("NewPauseReceiver: %v", err)
	}
	f := NewPFCFrame(MAC{})
	f.SetClassPause(4, 10) // 5120 ns
	events := r.Receive(f, 0)
	if len(events) != 1 || events[0].Kind != PauseApplied {
		t.Fatalf("receive events = %+v", events)
	}
	if !r.Paused(4, 500) {
		t.Fatal("class should be paused before detection")
	}
	if events := r.Tick(500 * time.Nanosecond); len(events) != 0 {
		t.Fatalf("unexpected early watchdog events: %+v", events)
	}
	events = r.Tick(1000 * time.Nanosecond)
	if len(events) != 1 || events[0].Kind != WatchdogTriggered {
		t.Fatalf("trigger events = %+v", events)
	}
	if r.Paused(4, 1000*time.Nanosecond) {
		t.Fatal("watchdog trigger did not override the pause")
	}
	if !r.InRecovery(4, 1000*time.Nanosecond) {
		t.Fatal("recovery window not active")
	}
	// PAUSE frames during recovery are ignored.
	events = r.Receive(f, 1500*time.Nanosecond)
	if len(events) != 1 || events[0].Kind != PauseIgnored {
		t.Fatalf("recovery receive events = %+v", events)
	}
	events = r.Tick(3000 * time.Nanosecond)
	if len(events) != 1 || events[0].Kind != WatchdogRecovered {
		t.Fatalf("recovery end events = %+v", events)
	}
	if r.InRecovery(4, 3000*time.Nanosecond) {
		t.Fatal("recovery window still active")
	}
	stats := r.Stats()
	if stats.Triggers != 1 || stats.Recoveries != 1 || stats.IgnoredFrames != 1 {
		t.Fatalf("watchdog stats = %+v", stats)
	}
	// After recovery a fresh PAUSE starts a new observation.
	events = r.Receive(f, 3100*time.Nanosecond)
	if len(events) != 1 || events[0].Kind != PauseApplied {
		t.Fatalf("post-recovery events = %+v", events)
	}
	if !r.Paused(4, 3200*time.Nanosecond) {
		t.Fatal("fresh pause not active")
	}
}

func TestPauseTimerExpiresWithoutWatchdog(t *testing.T) {
	r, err := NewPauseReceiver(1_000_000_000, WatchdogConfig{})
	if err != nil {
		t.Fatalf("NewPauseReceiver: %v", err)
	}
	f := NewPFCFrame(MAC{})
	f.SetClassPause(6, 5) // 2560 ns
	r.Receive(f, 0)
	events := r.Tick(2560 * time.Nanosecond)
	if len(events) != 1 || events[0].Kind != PauseExpired {
		t.Fatalf("expiry events = %+v", events)
	}
	if r.Paused(6, 2560*time.Nanosecond) {
		t.Fatal("pause active after expiry")
	}
}

func TestWatchdogRecoveryIsPerClass(t *testing.T) {
	cfg := WatchdogConfig{
		Enabled:       true,
		DetectionTime: 1000 * time.Nanosecond,
		RecoveryTime:  2000 * time.Nanosecond,
	}
	r, err := NewPauseReceiver(1_000_000_000, cfg)
	if err != nil {
		t.Fatalf("NewPauseReceiver: %v", err)
	}
	first := NewPFCFrame(MAC{})
	first.SetClassPause(1, 10)
	r.Receive(first, 0)
	if events := r.Tick(1000 * time.Nanosecond); len(events) != 1 || events[0].Class != 1 {
		t.Fatalf("trigger events = %+v", events)
	}

	both := NewPFCFrame(MAC{})
	both.SetClassPause(1, 10) // ignored while class 1 recovers
	both.SetClassPause(2, 10) // honored
	events := r.Receive(both, 1200*time.Nanosecond)
	var sawIgnored, sawApplied bool
	for _, ev := range events {
		if ev.Class == 1 && ev.Kind == PauseIgnored {
			sawIgnored = true
		}
		if ev.Class == 2 && ev.Kind == PauseApplied {
			sawApplied = true
		}
	}
	if !sawIgnored || !sawApplied {
		t.Fatalf("per-class watchdog events = %+v", events)
	}
	if r.Paused(1, 1200*time.Nanosecond) {
		t.Fatal("class 1 should be overridden during recovery")
	}
	if !r.Paused(2, 1200*time.Nanosecond) {
		t.Fatal("class 2 should be paused")
	}
}
