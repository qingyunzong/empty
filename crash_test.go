//go:build linux || darwin || freebsd || netbsd || openbsd || dragonfly || solaris || aix

package delayidx

import (
	"fmt"
	"os"
	"os/exec"
	"sort"
	"sync"
	"syscall"
	"testing"
	"time"
)

const (
	crashHelperEnv = "DELAYIDX_CRASH_HELPER"
	crashDirEnv    = "DELAYIDX_CRASH_DIR"
)

func TestCrashHelperProcess(t *testing.T) {
	if os.Getenv(crashHelperEnv) != "1" {
		t.Skip("subprocess helper")
	}
	dir := os.Getenv(crashDirEnv)
	ix, err := Open(dir,
		WithClock(fixedClock(testBase)),
		WithWALSize(2<<20, 32<<20),
		WithSyncMode(SyncOS),
	)
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(2)
	}
	const n = 3000
	for i := 0; i < n; i++ {
		id := fmt.Sprintf("s-%04d", i)
		due := testBase + int64(i%1000)*1_000_000
		if err := ix.ScheduleUnixNano(id, due, []byte{byte(i)}); err != nil {
			fmt.Fprintln(os.Stderr, err)
			os.Exit(2)
		}
	}
	for i := 0; i < n; i += 4 {
		if ok, err := ix.Cancel(fmt.Sprintf("s-%04d", i)); err != nil || !ok {
			fmt.Fprintln(os.Stderr, "cancel", i, ok, err)
			os.Exit(2)
		}
	}
	ds, err := ix.AdvanceUnixNano(testBase + 500_000_000)
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(2)
	}
	var ack []string
	for i, d := range ds {
		if i%3 == 0 {
			ack = append(ack, d.ID)
		}
	}
	if _, err := ix.Ack(ack...); err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(2)
	}
	// No Close: simulate SIGKILL while the WAL is live.
	if err := syscall.Kill(os.Getpid(), syscall.SIGKILL); err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(2)
	}
	select {}
}

func TestCrashRecoveryConservesPendingSet(t *testing.T) {
	dir := t.TempDir()
	cmd := exec.Command(os.Args[0], "-test.run=^TestCrashHelperProcess$")
	cmd.Env = append(os.Environ(), crashHelperEnv+"=1", crashDirEnv+"="+dir)
	if out, err := cmd.CombinedOutput(); err == nil {
		t.Fatalf("helper exited normally, output=%s", out)
	}

	// Reconstruct the expected live set from the helper's deterministic
	// sequence.
	const n = 3000
	live := make(map[string]bool, n)
	for i := 0; i < n; i++ {
		live[fmt.Sprintf("s-%04d", i)] = true
	}
	for i := 0; i < n; i += 4 {
		delete(live, fmt.Sprintf("s-%04d", i))
	}
	type dueItem struct {
		id  string
		due int
		i   int
	}
	var due []dueItem
	for i := 0; i < n; i++ {
		if i%1000 <= 500 && i%4 != 0 {
			due = append(due, dueItem{id: fmt.Sprintf("s-%04d", i), due: i % 1000, i: i})
		}
	}
	sort.Slice(due, func(i, j int) bool {
		if due[i].due != due[j].due {
			return due[i].due < due[j].due
		}
		return due[i].i < due[j].i
	})
	ack := make(map[string]bool)
	for i, it := range due {
		if i%3 == 0 {
			ack[it.id] = true
		}
	}
	for id := range ack {
		delete(live, id)
	}

	ix := openTest(t, dir)
	defer ix.Close()
	if ix.Pending() != len(live) {
		t.Fatalf("pending=%d want %d", ix.Pending(), len(live))
	}
	ds, err := ix.AdvanceUnixNano(testBase + 10_000_000_000)
	if err != nil {
		t.Fatal(err)
	}
	if len(ds) != len(live) {
		t.Fatalf("delivered=%d want %d", len(ds), len(live))
	}
	seen := make(map[string]bool, len(ds))
	for _, d := range ds {
		if !live[d.ID] {
			t.Fatalf("cancelled/acked message resurrected: %s", d.ID)
		}
		if seen[d.ID] {
			t.Fatalf("duplicate delivery: %s", d.ID)
		}
		seen[d.ID] = true
	}
}

func TestCrashConcurrentHelperProcess(t *testing.T) {
	if os.Getenv(crashHelperEnv) != "2" {
		t.Skip("subprocess helper")
	}
	dir := os.Getenv(crashDirEnv)
	ready := os.Getenv("DELAYIDX_CRASH_READY")
	ix, err := Open(dir,
		WithClock(fixedClock(testBase)),
		WithWALSize(1<<20, 2<<20),
		WithSyncMode(SyncOS),
	)
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(2)
	}
	fail := func(args ...any) {
		fmt.Fprintln(os.Stderr, args...)
		os.Exit(2)
	}
	var wg sync.WaitGroup
	for w := 0; w < 8; w++ {
		wg.Add(1)
		go func(w int) {
			defer wg.Done()
			for n := 0; ; n++ {
				id := fmt.Sprintf("z%d-%d", w, n)
				if err := ix.ScheduleUnixNano(id, testBase+int64(time.Hour)+int64(n%1000)*int64(time.Millisecond), nil); err != nil {
					fail("schedule", err)
				}
				if n%2 == 0 {
					if _, err := ix.Cancel(id); err != nil {
						fail("cancel", err)
					}
				}
				if n%1024 == 0 {
					_ = ix.Compact()
				}
			}
		}(w)
	}
	go func() {
		for {
			ds, err := ix.AdvanceUnixNano(testBase + 2*int64(time.Hour))
			if err != nil {
				fail("advance", err)
			}
			if len(ds) > 0 {
				if _, err := ix.AckDeliveries(ds); err != nil {
					fail("ack", err)
				}
			}
		}
	}()
	if err := os.WriteFile(ready, []byte("ready"), 0o600); err != nil {
		fail(err)
	}
	select {}
}

func TestCrashDuringConcurrentWrites(t *testing.T) {
	dir := t.TempDir()
	ready := dir + ".ready"
	defer os.Remove(ready)
	cmd := exec.Command(os.Args[0], "-test.run=^TestCrashConcurrentHelperProcess$")
	cmd.Env = append(os.Environ(),
		crashHelperEnv+"=2",
		crashDirEnv+"="+dir,
		"DELAYIDX_CRASH_READY="+ready,
	)
	if err := cmd.Start(); err != nil {
		t.Fatal(err)
	}
	deadline := time.Now().Add(5 * time.Second)
	for {
		if _, err := os.Stat(ready); err == nil {
			break
		}
		if time.Now().After(deadline) {
			cmd.Process.Kill()
			cmd.Wait()
			t.Fatal("helper did not become ready")
		}
		time.Sleep(time.Millisecond)
	}
	time.Sleep(40 * time.Millisecond)
	if err := cmd.Process.Kill(); err != nil {
		t.Fatal(err)
	}
	_ = cmd.Wait()

	ix := openTest(t, dir)
	pending := ix.Pending()
	ds, err := ix.AdvanceUnixNano(testBase + 3*int64(time.Hour))
	if err != nil {
		ix.Close()
		t.Fatal(err)
	}
	if len(ds) != pending {
		ix.Close()
		t.Fatalf("advance=%d pending=%d", len(ds), pending)
	}
	seen := make(map[string]bool, len(ds))
	for _, d := range ds {
		if seen[d.ID] {
			ix.Close()
			t.Fatalf("duplicate after crash: %s", d.ID)
		}
		seen[d.ID] = true
	}
	if n, err := ix.AckDeliveries(ds); err != nil || n != len(ds) {
		ix.Close()
		t.Fatalf("ack n=%d err=%v", n, err)
	}
	if ix.Pending() != 0 {
		ix.Close()
		t.Fatalf("pending after ack=%d", ix.Pending())
	}
	if err := ix.Close(); err != nil {
		t.Fatal(err)
	}
	ix = openTest(t, dir)
	defer ix.Close()
	if ix.Pending() != 0 {
		t.Fatalf("acked messages returned after reopen: %d", ix.Pending())
	}
}
