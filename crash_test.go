package compilecache

import (
	"bytes"
	"errors"
	"fmt"
	"os"
	"os/exec"
	"sync"
	"syscall"
	"testing"
	"time"
)

const (
	crashWorkerEnv  = "CC_COMPILECACHE_CRASH_WORKER"
	crashStressEnv  = "CC_COMPILECACHE_CRASH_STRESS"
	crashDirEnv     = "CC_COMPILECACHE_CRASH_DIR"
	crashEntryCount = 500
)

func TestCrashKillDeterministicCascade(t *testing.T) {
	if os.Getenv(crashWorkerEnv) == "1" {
		runDeterministicCrashWorker()
		return
	}

	dir := t.TempDir()
	command := exec.Command(os.Args[0], "-test.run=^TestCrashKillDeterministicCascade$")
	command.Env = append(os.Environ(), crashWorkerEnv+"=1", crashDirEnv+"="+dir)
	var output bytes.Buffer
	command.Stdout = &output
	command.Stderr = &output
	killSignal := func(waitErr error) bool {
		var exitError *exec.ExitError
		if !errors.As(waitErr, &exitError) || exitError.ProcessState == nil {
			return false
		}
		waitStatus, ok := exitError.ProcessState.Sys().(syscall.WaitStatus)
		return ok && waitStatus.Signaled() && waitStatus.Signal() == syscall.SIGKILL
	}

	if err := command.Start(); err != nil {
		t.Fatalf("start crash worker: %v", err)
	}
	waitErr := command.Wait()
	if !killSignal(waitErr) {
		t.Fatalf("worker wait=%v output:\n%s", waitErr, output.String())
	}

	recovered, err := Open(dir)
	if err != nil {
		t.Fatalf("Open after SIGKILL: %v\noutput:\n%s", err, output.String())
	}
	defer recovered.Close()

	stats := recovered.Stats()
	if stats.Entries != 0 {
		t.Fatalf("expected cascade to remove all %d entries, stats=%+v", crashEntryCount, stats)
	}
	for i := 0; i < crashEntryCount; i++ {
		key := Key(fmt.Sprintf("src-%06d", i))
		if recovered.Has(key) {
			t.Fatalf("dirty cascade entry %s hit after SIGKILL", key)
		}
	}
	if !recovered.IsInvalidated("header.h") {
		t.Fatal("cascade tombstone missing after SIGKILL")
	}
	if err := recovered.Validate(); err != nil {
		t.Fatalf("Validate after crash: %v", err)
	}
}

func runDeterministicCrashWorker() {
	dir := os.Getenv(crashDirEnv)
	cache, err := Open(dir)
	if err != nil {
		fmt.Fprintf(os.Stderr, "worker open: %v\n", err)
		os.Exit(2)
	}
	for i := 0; i < crashEntryCount; i++ {
		key := Key(fmt.Sprintf("src-%06d", i))
		if err := cache.Put(key, []byte("compiled-index"), Key("header.h")); err != nil {
			fmt.Fprintf(os.Stderr, "worker put %d: %v\n", i, err)
			os.Exit(3)
		}
	}
	if _, err := cache.Invalidate(Key("header.h")); err != nil {
		fmt.Fprintf(os.Stderr, "worker invalidate: %v\n", err)
		os.Exit(4)
	}

	if err := syscall.Kill(os.Getpid(), syscall.SIGKILL); err != nil {
		fmt.Fprintf(os.Stderr, "self kill: %v\n", err)
		os.Exit(5)
	}
	for {
	}
}

func TestCrashConcurrentWritesAndCascade(t *testing.T) {
	if os.Getenv(crashStressEnv) == "1" {
		runConcurrentCrashWorker()
		return
	}

	dir := t.TempDir()
	command := exec.Command(os.Args[0], "-test.run=^TestCrashConcurrentWritesAndCascade$")
	command.Env = append(os.Environ(), crashStressEnv+"=1", crashDirEnv+"="+dir)
	var output bytes.Buffer
	command.Stdout = &output
	command.Stderr = &output
	killSignal := func(waitErr error) bool {
		var exitError *exec.ExitError
		if !errors.As(waitErr, &exitError) || exitError.ProcessState == nil {
			return false
		}
		waitStatus, ok := exitError.ProcessState.Sys().(syscall.WaitStatus)
		return ok && waitStatus.Signaled() && waitStatus.Signal() == syscall.SIGKILL
	}

	if err := command.Start(); err != nil {
		t.Fatalf("start stress worker: %v", err)
	}
	waitErr := command.Wait()
	if !killSignal(waitErr) {
		t.Fatalf("stress worker wait=%v output:\n%s", waitErr, output.String())
	}

	recovered, err := Open(dir)
	if err != nil {
		t.Fatalf("Open after concurrent SIGKILL failed: %v\noutput:\n%s", err, output.String())
	}
	defer recovered.Close()
	if err := recovered.Validate(); err != nil {
		t.Fatalf("Validate after concurrent crash: %v\nreport=%+v", err, recovered.RecoveryReport())
	}
	t.Logf("recovered stats=%+v report=%+v", recovered.Stats(), recovered.RecoveryReport())
}

func runConcurrentCrashWorker() {
	dir := os.Getenv(crashDirEnv)
	cache, err := Open(dir, WithSnapshotThreshold(0))
	if err != nil {
		fmt.Fprintf(os.Stderr, "stress open: %v\n", err)
		os.Exit(2)
	}

	var waitGroup sync.WaitGroup
	for worker := 0; worker < 8; worker++ {
		waitGroup.Add(1)
		go func(worker int) {
			defer waitGroup.Done()
			for i := 0; i < 20000; i++ {
				key := Key(fmt.Sprintf("stress-%d-%08d", worker, i))
				dependency := Key(fmt.Sprintf("h-%02d", i%32))
				_ = cache.Put(key, []byte("index"), dependency)
			}
		}(worker)
	}

	waitGroup.Add(1)
	go func() {
		defer waitGroup.Done()
		for i := 0; i < 20000; i++ {
			_, _ = cache.Invalidate(Key(fmt.Sprintf("h-%02d", i%32)))
		}
	}()

	time.Sleep(500 * time.Millisecond)
	_ = syscall.Kill(os.Getpid(), syscall.SIGKILL)
	for {
	}
}
