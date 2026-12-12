//go:build linux

package configstore

import (
	"bytes"
	"fmt"
	"math/rand"
	"os"
	"os/exec"
	"strconv"
	"syscall"
	"testing"
	"time"
)

func TestCrashProcessHelper(t *testing.T) {
	if os.Getenv("CONFIGSTORE_CRASH_HELPER") != "1" {
		t.Skip("crash helper runs only inside the SIGKILL subprocess")
	}

	dir := os.Getenv("CONFIGSTORE_DIR")
	store, err := Open(dir, WithRetentionPolicy(RetentionPolicy{KeepLast: 100000}))
	if err != nil {
		fmt.Fprintln(os.Stderr, "helper open:", err)
		os.Exit(2)
	}

	base := int64(store.Current().Version())
	go func() {
		for sequence := base + 1; ; sequence++ {
			marker := []byte(strconv.FormatInt(sequence, 10))
			_, commitErr := store.Commit([]Change{
				Set("/crash/marker", marker),
				Set(fmt.Sprintf("/crash/seq/%06d", sequence), []byte("committed")),
			})
			if commitErr != nil {
				fmt.Fprintln(os.Stderr, "helper commit:", commitErr)
				return
			}
		}
	}()

	delay := time.Duration(10+rand.Intn(70)) * time.Millisecond
	time.Sleep(delay)
	if err := syscall.Kill(syscall.Getpid(), syscall.SIGKILL); err != nil {
		fmt.Fprintln(os.Stderr, "kill self:", err)
		os.Exit(3)
	}
	time.Sleep(time.Second)
}

func TestSIGKILLRestartMonotonicAndNoTornVersions(t *testing.T) {
	if testing.Short() {
		t.Skip("SIGKILL restart test is disabled in -short mode")
	}

	dir := t.TempDir()
	previousRecoveredVersion := uint64(0)
	postCrashVersions := make(map[uint64]struct{})

	for cycle := 0; cycle < 3; cycle++ {
		command := exec.Command(os.Args[0], "-test.run=^TestCrashProcessHelper$")
		command.Env = append(os.Environ(),
			"CONFIGSTORE_CRASH_HELPER=1",
			"CONFIGSTORE_DIR="+dir,
		)
		var stdout, stderr bytes.Buffer
		command.Stdout = &stdout
		command.Stderr = &stderr

		err := command.Run()
		if err == nil {
			t.Fatalf("crash helper cycle %d exited normally; output:\n%s\n%s", cycle, stdout.String(), stderr.String())
		}
		exitError, ok := err.(*exec.ExitError)
		if !ok {
			t.Fatalf("crash helper cycle %d error = %v, stderr=%s", cycle, err, stderr.String())
		}
		waitStatus, ok := exitError.Sys().(syscall.WaitStatus)
		if !ok || waitStatus.Signal() != syscall.SIGKILL {
			t.Fatalf("crash helper cycle %d signal = %v, want SIGKILL; stderr=%s",
				cycle, exitError.Sys(), stderr.String())
		}

		store, err := Open(dir, WithRetentionPolicy(RetentionPolicy{KeepLast: 100000}))
		if err != nil {
			t.Fatalf("reopen after SIGKILL cycle %d: %v\nstderr=%s", cycle, err, stderr.String())
		}
		recoveredVersion := store.Current().Version()
		if recoveredVersion <= previousRecoveredVersion {
			t.Fatalf("cycle %d recovered version %d not strictly greater than previous %d",
				cycle, recoveredVersion, previousRecoveredVersion)
		}

		for version := uint64(1); version <= recoveredVersion; version++ {
			marker, ok, err := store.GetVersion(version, "/crash/marker")
			if err != nil {
				t.Fatalf("cycle %d read marker version %d: %v", cycle, version, err)
			}
			if !ok || string(marker) != strconv.FormatUint(version, 10) {
				t.Fatalf("cycle %d marker at version %d = %q ok=%v; torn or non-monotonic state",
					cycle, version, marker, ok)
			}
			if _, isPostCrash := postCrashVersions[version]; !isPostCrash {
				seqPath := fmt.Sprintf("/crash/seq/%06d", version)
				if _, ok, err := store.GetVersion(version, seqPath); err != nil || !ok {
					t.Fatalf("cycle %d atomic batch member %s missing at version %d: ok=%v err=%v",
						cycle, seqPath, version, ok, err)
				}
			}
		}

		postVersion := recoveredVersion + 1
		postCrashVersions[postVersion] = struct{}{}
		next, err := store.Commit([]Change{
			Set("/crash/marker", []byte(strconv.FormatUint(postVersion, 10))),
			Set("/crash/recovered", []byte("yes")),
		})
		if err != nil {
			t.Fatalf("commit after crash cycle %d: %v", cycle, err)
		}
		if next != postVersion {
			t.Fatalf("post-crash version = %d, want %d", next, postVersion)
		}
		if err := store.Close(); err != nil {
			t.Fatalf("close after cycle %d: %v", cycle, err)
		}
		previousRecoveredVersion = postVersion
	}
}

func TestCompactionCrashHelper(t *testing.T) {
	if os.Getenv("CONFIGSTORE_COMPACTION_HELPER") != "1" {
		t.Skip("compaction crash helper runs only inside the SIGKILL subprocess")
	}

	dir := os.Getenv("CONFIGSTORE_DIR")
	store, err := Open(dir,
		WithAutoReclaim(false),
		WithRetentionPolicy(RetentionPolicy{KeepLast: 1, WALCompactionBytes: 1 << 20}),
	)
	if err != nil {
		fmt.Fprintln(os.Stderr, "compaction helper open:", err)
		os.Exit(2)
	}

	base := store.Current().Version()
	go func() {
		for i := 0; ; i++ {
			version := base + uint64(i) + 1
			_, commitErr := store.Commit([]Change{
				Set(fmt.Sprintf("/compact/update/%06d", i), bytes.Repeat([]byte("c"), 2048)),
				Set("/compact/marker", []byte(strconv.FormatUint(version, 10))),
			})
			if commitErr != nil {
				fmt.Fprintln(os.Stderr, "compaction helper commit:", commitErr)
				return
			}
			if _, reclaimErr := store.Reclaim(); reclaimErr != nil {
				fmt.Fprintln(os.Stderr, "compaction helper reclaim:", reclaimErr)
				return
			}
		}
	}()

	delay := time.Duration(20+rand.Intn(120)) * time.Millisecond
	time.Sleep(delay)
	if err := syscall.Kill(syscall.Getpid(), syscall.SIGKILL); err != nil {
		fmt.Fprintln(os.Stderr, "compaction helper kill self:", err)
		os.Exit(3)
	}
	time.Sleep(time.Second)
}

func TestSIGKILLDuringCompactionRecoversCleanly(t *testing.T) {
	if testing.Short() {
		t.Skip("compaction SIGKILL test is disabled in -short mode")
	}

	dir := t.TempDir()
	seed, err := Open(dir, WithRetentionPolicy(RetentionPolicy{KeepLast: 1}))
	if err != nil {
		t.Fatal(err)
	}
	for i := 0; i < 96; i++ {
		path := fmt.Sprintf("/seed/data/%03d", i%64)
		if _, err := seed.Commit([]Change{Set(path, bytes.Repeat([]byte("d"), 4096))}); err != nil {
			t.Fatal(err)
		}
	}
	if err := seed.Close(); err != nil {
		t.Fatal(err)
	}

	for cycle := 0; cycle < 2; cycle++ {
		command := exec.Command(os.Args[0], "-test.run=^TestCompactionCrashHelper$")
		command.Env = append(os.Environ(),
			"CONFIGSTORE_COMPACTION_HELPER=1",
			"CONFIGSTORE_DIR="+dir,
		)
		var stderr bytes.Buffer
		command.Stderr = &stderr
		if err := command.Run(); err == nil {
			t.Fatalf("compaction helper cycle %d was not killed", cycle)
		} else if exitError, ok := err.(*exec.ExitError); !ok {
			t.Fatalf("compaction helper cycle %d: %v", cycle, err)
		} else if waitStatus, ok := exitError.Sys().(syscall.WaitStatus); !ok || waitStatus.Signal() != syscall.SIGKILL {
			t.Fatalf("compaction helper cycle %d signal=%v stderr=%s", cycle, exitError.Sys(), stderr.String())
		}

		store, err := Open(dir, WithRetentionPolicy(RetentionPolicy{KeepLast: 1}))
		if err != nil {
			t.Fatalf("reopen after compaction kill cycle %d: %v\nstderr=%s", cycle, err, stderr.String())
		}
		currentVersion := store.Current().Version()
		t.Logf("compaction crash cycle %d recovered version=%d", cycle, currentVersion)
		if currentVersion < 96 {
			t.Fatalf("current version after compaction crash = %d, want at least 96", currentVersion)
		}
		for key := 0; key < 64; key++ {
			path := fmt.Sprintf("/seed/data/%03d", key)
			value, ok, err := store.Get(path)
			if err != nil || !ok || len(value) != 4096 {
				t.Fatalf("seed key %d after compaction crash: len=%d ok=%v err=%v", key, len(value), ok, err)
			}
		}
		nextVersion, err := store.Commit([]Change{Set("/after/compaction/crash", []byte("ok"))})
		if err != nil {
			t.Fatalf("commit after compaction crash: %v", err)
		}
		if nextVersion != currentVersion+1 {
			t.Fatalf("version after recovery = %d, want %d", nextVersion, currentVersion+1)
		}
		if err := store.Close(); err != nil {
			t.Fatalf("close after compaction crash cycle %d: %v", cycle, err)
		}
	}
}
