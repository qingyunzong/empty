package expiryguard

import (
	"bytes"
	"context"
	"encoding/json"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"testing"
	"time"

	"prescreen.local/ps-28ebbc6b6b/cleanuplog"
	"prescreen.local/ps-28ebbc6b6b/sweep"
)

const crashHelperExitCode = 7

func TestCrashRestartIntermediateStates(t *testing.T) {
	scenarios := []string{
		"log_ahead",
		"physical_removed_manifest_stale",
		"manifest_applied_completion_missing",
	}

	for _, scenario := range scenarios {
		t.Run(scenario, func(t *testing.T) {
			dir := t.TempDir()
			runCrashSubprocess(t, dir, scenario)
			verifyCrashRecovery(t, dir)
		})
	}
}

func runCrashSubprocess(t *testing.T, dir, scenario string) {
	t.Helper()
	executable, err := os.Executable()
	if err != nil {
		t.Fatal(err)
	}

	cmd := exec.Command(executable, "-test.run=^TestCrashRestartHelper$", "-test.count=1")
	cmd.Env = append(os.Environ(),
		"GUARD_CRASH_DIR="+dir,
		"GUARD_CRASH_SCENARIO="+scenario,
	)
	var output bytes.Buffer
	cmd.Stdout = &output
	cmd.Stderr = &output

	err = cmd.Run()
	if err == nil {
		t.Fatalf("crash helper exited successfully; expected deliberate crash\noutput:\n%s", output.String())
	}
	exitError, ok := err.(*exec.ExitError)
	if !ok {
		t.Fatalf("crash helper error=%v output:\n%s", err, output.String())
	}
	if exitError.ExitCode() != crashHelperExitCode {
		t.Fatalf("crash helper exit code=%d want %d\noutput:\n%s", exitError.ExitCode(), crashHelperExitCode, output.String())
	}
}

func verifyCrashRecovery(t *testing.T, dir string) {
	t.Helper()
	refsData, err := os.ReadFile(filepath.Join(dir, "crash-refs.json"))
	if err != nil {
		t.Fatal(err)
	}
	var refs []cleanuplog.Item
	if err := json.Unmarshal(refsData, &refs); err != nil {
		t.Fatal(err)
	}

	openVerified := func(label string) *Engine {
		t.Helper()
		engine, err := Open(Options{Dir: dir, MaxSegmentRecords: 2})
		if err != nil {
			t.Fatalf("%s Open recovery: %v", label, err)
		}
		t.Cleanup(func() { _ = engine.Close() })

		for _, ref := range refs {
			if _, ok := engine.fences.Reaped(ref.Key, ref.Version); !ok {
				t.Fatalf("%s missing exact fence for %s version %d", label, ref.Key, ref.Version)
			}
		}
		return engine
	}

	engine := openVerified("first recovery")
	for i, ref := range refs {
		want := fmt.Sprintf("NEW-SURVIVE-%02d", i)
		got, err := engine.Get(ref.Key)
		if err != nil {
			t.Fatalf("first recovery Get %s: %v", ref.Key, err)
		}
		if string(got) != want {
			t.Fatalf("old value resurrection after crash recovery for %s: got %q want %q", ref.Key, got, want)
		}
	}
	assertRawValuesAbsent(t, engine, "OLD-RESURRECT")

	records, err := engine.CleanupLog().ReadAll()
	if err != nil {
		t.Fatal(err)
	}
	if len(records) < 2 || records[0].Kind != cleanuplog.KindBatch || records[len(records)-1].Kind != cleanuplog.KindCompleted {
		t.Fatalf("recovery did not produce ordered batch/completion log: %+v", records)
	}
	if !engine.manifest.HasBatch(records[0].Seq) || engine.manifest.CleanupSeq != records[0].Seq {
		t.Fatalf("manifest not reconciled to cleanup seq %d: %+v", records[0].Seq, engine.manifest)
	}
	if report, err := engine.Cleanup(context.Background()); err != nil || report.ItemsRemoved != 0 {
		t.Fatalf("post-recovery cleanup report=%+v err=%v", report, err)
	}
	if err := engine.Close(); err != nil {
		t.Fatal(err)
	}

	for restart := 0; restart < 2; restart++ {
		reopened := openVerified(fmt.Sprintf("restart-%d", restart))
		for i, ref := range refs {
			got, err := reopened.Get(ref.Key)
			if err != nil {
				t.Fatalf("restart %d Get %s: %v", restart, ref.Key, err)
			}
			if want := fmt.Sprintf("NEW-SURVIVE-%02d", i); string(got) != want {
				t.Fatalf("restart %d changed %s: got %q want %q", restart, ref.Key, got, want)
			}
		}
		assertRawValuesAbsent(t, reopened, "OLD-RESURRECT")
		if err := reopened.Close(); err != nil {
			t.Fatal(err)
		}
	}
}

func TestCrashRestartHelper(t *testing.T) {
	dir := os.Getenv("GUARD_CRASH_DIR")
	scenario := os.Getenv("GUARD_CRASH_SCENARIO")
	if dir == "" || scenario == "" {
		t.Skip("crash helper only runs as a subprocess")
	}
	if err := runCrashScenario(dir, scenario); err != nil {
		fmt.Fprintf(os.Stderr, "crash helper scenario %s failed: %v\n", scenario, err)
		os.Exit(1)
	}
	os.Exit(crashHelperExitCode)
}

func runCrashScenario(dir, scenario string) error {
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return err
	}
	engine, err := Open(Options{Dir: dir, MaxSegmentRecords: 2})
	if err != nil {
		return err
	}

	const keyCount = 12
	refs := make([]cleanuplog.Item, 0, keyCount)
	for i := 0; i < keyCount; i++ {
		key := fmt.Sprintf("crash-key-%02d", i)
		expiredAt := time.Now().Add(-time.Hour)
		oldValue := []byte(fmt.Sprintf("OLD-RESURRECT-%02d", i))
		oldVersion, err := engine.PutWithExpiry(key, oldValue, expiredAt)
		if err != nil {
			return err
		}
		newValue := []byte(fmt.Sprintf("NEW-SURVIVE-%02d", i))
		if _, err := engine.Put(key, newValue, 24*time.Hour); err != nil {
			return err
		}
		refs = append(refs, cleanuplog.Item{
			Key:               key,
			Version:           oldVersion,
			ExpiresAtUnixNano: expiredAt.UnixNano(),
		})
	}
	if err := engine.Close(); err != nil {
		return err
	}

	refsData, err := json.MarshalIndent(refs, "", "  ")
	if err != nil {
		return err
	}
	if err := os.WriteFile(filepath.Join(dir, "crash-refs.json"), refsData, 0o644); err != nil {
		return err
	}

	log, err := cleanuplog.Open(filepath.Join(dir, "cleanup.log"))
	if err != nil {
		return err
	}
	batch, err := log.Append(cleanuplog.Record{
		Kind:  cleanuplog.KindBatch,
		Items: refs,
	})
	if err != nil {
		_ = log.Close()
		return err
	}

	switch scenario {
	case "log_ahead":
		return log.Close()

	case "physical_removed_manifest_stale":
		store, err := openSegmentStore(filepath.Join(dir, "segments"), Options{MaxSegmentRecords: 2})
		if err != nil {
			_ = log.Close()
			return err
		}
		if _, err := store.ReclaimItems(context.Background(), refs); err != nil {
			_ = store.Close()
			_ = log.Close()
			return err
		}
		if err := store.Close(); err != nil {
			_ = log.Close()
			return err
		}
		return log.Close()

	case "manifest_applied_completion_missing":
		store, err := openSegmentStore(filepath.Join(dir, "segments"), Options{MaxSegmentRecords: 2})
		if err != nil {
			_ = log.Close()
			return err
		}
		updatedLayers, err := store.ReclaimItems(context.Background(), refs)
		if err != nil {
			_ = store.Close()
			_ = log.Close()
			return err
		}
		if err := store.Close(); err != nil {
			_ = log.Close()
			return err
		}

		manifest, err := sweep.LoadManifest(filepath.Join(dir, sweep.ManifestName))
		if err != nil {
			_ = log.Close()
			return err
		}
		manifest.ApplyReclaim(refs, updatedLayers, batch.Seq)
		if err := sweep.SaveManifest(filepath.Join(dir, sweep.ManifestName), manifest); err != nil {
			_ = log.Close()
			return err
		}
		return log.Close()

	default:
		_ = log.Close()
		return fmt.Errorf("unknown crash scenario %q", scenario)
	}
}
