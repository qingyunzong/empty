package flipcommit_test

import (
	"context"
	"errors"
	"testing"

	"prescreen.local/ps-5ccd1f8de7/flipcommit"
)

// TestCutPointCrashMatrix crashes the engine in-process at every named cut
// point, reopens the directory and requires convergence to the exact clean
// golden state for the commit boundary reached.
func TestCutPointCrashMatrix(t *testing.T) {
	goldenV1Root, goldenV1Manifest, goldenV1Hist := goldenState(t, false)
	goldenV2Root, goldenV2Manifest, goldenV2Hist := goldenState(t, true)

	for _, cut := range flipcommit.AllCuts() {
		cut := cut
		t.Run("crash_"+string(cut), func(t *testing.T) {
			root := t.TempDir()
			seedRoot(t, root)

			controller := flipcommit.NewFaultController(flipcommit.FaultPlan{
				Cut:  cut,
				Mode: flipcommit.FaultCrash,
			})
			// Keep the seeded-root Open recovery clean; arm only the merge.
			controller.SetActive(false)
			crashed := openEngineNoCleanup(t, root, controller)
			controller.SetActive(true)
			_, mergeErr := crashed.Merge(context.Background(),
				buildRequest(canonicalRetire(), canonicalNewShards(), controller))
			if !errors.Is(mergeErr, flipcommit.ErrSimulatedCrash) {
				t.Fatalf("cut %s: Merge error = %v, want ErrSimulatedCrash", cut, mergeErr)
			}
			// Simulated death already closed handles; Close must be harmless.
			if err := crashed.Close(); err != nil {
				t.Fatalf("close crashed engine: %v", err)
			}

			recovered := openEngine(t, root, nil)
			report, err := recovered.Reconcile(context.Background())
			if err != nil {
				t.Fatalf("recovery Reconcile: %v", err)
			}
			wantVersion := wantVersionForCut(cut)
			if report.FinalVersion != wantVersion {
				t.Fatalf("final version = %d, want %d (report=%+v)", report.FinalVersion, wantVersion, report)
			}
			if wantVersion == 1 {
				assertConvergedToGolden(t, root, goldenV1Root, recovered, 1, goldenV1Manifest, goldenV1Hist)
			} else {
				assertConvergedToGolden(t, root, goldenV2Root, recovered, 2, goldenV2Manifest, goldenV2Hist)
			}

			// A second reconciliation must be a no-op sweep.
			second, err := recovered.Reconcile(context.Background())
			if err != nil {
				t.Fatalf("second Reconcile: %v", err)
			}
			if len(second.Cleanup.RemovedStagingDirs)+len(second.Cleanup.RemovedTempFiles)+
				len(second.Cleanup.RemovedOrphanManifests)+len(second.Cleanup.RemovedOrphanTables) != 0 {
				t.Fatalf("second reconcile left cleanup work: %+v", second.Cleanup)
			}
			if second.PointerFixed || second.ManifestFileRewritten || second.HistRebuilt {
				t.Fatalf("second reconcile rewrote stable state: %+v", second)
			}
		})
	}
}

// TestCutPointErrorMatrix injects a plain error at every cut. Pre-commit
// cuts must roll back to v1; post-commit cuts leave a durable v2 record
// whose missing finalization is completed by restart reconciliation.
func TestCutPointErrorMatrix(t *testing.T) {
	goldenV1Root, goldenV1Manifest, goldenV1Hist := goldenState(t, false)
	goldenV2Root, goldenV2Manifest, goldenV2Hist := goldenState(t, true)

	for _, cut := range flipcommit.AllCuts() {
		cut := cut
		t.Run("error_"+string(cut), func(t *testing.T) {
			root := t.TempDir()
			seedRoot(t, root)

			controller := flipcommit.NewFaultController(flipcommit.FaultPlan{
				Cut:  cut,
				Mode: flipcommit.FaultError,
			})
			controller.SetActive(false)
			engine := openEngineNoCleanup(t, root, controller)
			controller.SetActive(true)
			_, mergeErr := engine.Merge(context.Background(),
				buildRequest(canonicalRetire(), canonicalNewShards(), controller))
			if !errors.Is(mergeErr, flipcommit.ErrFaultInjected) {
				t.Fatalf("cut %s: Merge error = %v, want ErrFaultInjected", cut, mergeErr)
			}
			if err := engine.Close(); err != nil {
				t.Fatalf("close faulted engine: %v", err)
			}

			recovered := openEngine(t, root, nil)
			report, err := recovered.Reconcile(context.Background())
			if err != nil {
				t.Fatalf("recovery Reconcile: %v", err)
			}
			wantVersion := wantVersionForCut(cut)
			if report.FinalVersion != wantVersion {
				t.Fatalf("final version = %d, want %d", report.FinalVersion, wantVersion)
			}
			if wantVersion == 1 {
				assertConvergedToGolden(t, root, goldenV1Root, recovered, 1, goldenV1Manifest, goldenV1Hist)
			} else {
				assertConvergedToGolden(t, root, goldenV2Root, recovered, 2, goldenV2Manifest, goldenV2Hist)
			}
		})
	}
}

// TestLogTailDamage verifies torn partial frames and checksum-corrupt full
// frames are rejected and truncated, rolling the transaction back to the
// last valid committed version while its published artifacts are reaped.
func TestLogTailDamage(t *testing.T) {
	goldenV1Root, goldenV1Manifest, goldenV1Hist := goldenState(t, false)

	for _, mode := range []flipcommit.FaultMode{flipcommit.FaultTornLog, flipcommit.FaultCorruptLog} {
		mode := mode
		t.Run(mode.String(), func(t *testing.T) {
			root := t.TempDir()
			seedRoot(t, root)

			controller := flipcommit.NewFaultController(flipcommit.FaultPlan{
				Cut:  flipcommit.CutLogAppend,
				Mode: mode,
			})
			controller.SetActive(false)
			crashed := openEngineNoCleanup(t, root, controller)
			controller.SetActive(true)
			_, mergeErr := crashed.Merge(context.Background(),
				buildRequest(canonicalRetire(), canonicalNewShards(), controller))
			if !errors.Is(mergeErr, flipcommit.ErrSimulatedCrash) {
				t.Fatalf("Merge error = %v, want ErrSimulatedCrash", mergeErr)
			}
			_ = crashed.Close()

			recovered := openEngine(t, root, nil)
			// Open already ran recovery and truncated the tail; inspect its
			// saved report before the idempotent explicit reconcile.
			report := recovered.LastReconcileReport()
			if !report.TornTailTruncated || report.TornTailBytes == 0 {
				t.Fatalf("expected torn tail truncation, report=%+v", report)
			}
			if report.ReplayedCommits != 1 || report.FinalVersion != 1 {
				t.Fatalf("damage must roll back to v1, report=%+v", report)
			}
			if _, err := recovered.Reconcile(context.Background()); err != nil {
				t.Fatalf("idempotent reconcile: %v", err)
			}
			assertConvergedToGolden(t, root, goldenV1Root, recovered, 1, goldenV1Manifest, goldenV1Hist)
		})
	}
}

// TestCrashAtEveryCutThenRepeatedRestart ensures convergence survives a
// second crash during recovery finalization as well.
func TestCrashThenCrashDuringReconcile(t *testing.T) {
	goldenV2Root, goldenV2Manifest, goldenV2Hist := goldenState(t, true)

	root := t.TempDir()
	seedRoot(t, root)

	first := flipcommit.NewFaultController(flipcommit.FaultPlan{
		Cut:  flipcommit.CutPointerFlip,
		Mode: flipcommit.FaultCrash,
	})
	firstEngine := openEngineNoCleanup(t, root, first)
	_, err := firstEngine.Merge(context.Background(), buildRequest(canonicalRetire(), canonicalNewShards(), first))
	if !errors.Is(err, flipcommit.ErrSimulatedCrash) {
		t.Fatalf("first crash: %v", err)
	}
	_ = firstEngine.Close()

	// Second engine's startup recovery crashes at histogram temp write
	// while catching up the committed v2 record.
	second := flipcommit.NewFaultController(flipcommit.FaultPlan{
		Cut:  flipcommit.CutHistTmpWritten,
		Mode: flipcommit.FaultCrash,
	})
	_, err = flipcommit.Open(root, flipcommit.Config{
		BucketCount: testBuckets,
		Faults:      second,
	})
	if !errors.Is(err, flipcommit.ErrSimulatedCrash) {
		t.Fatalf("second open/recovery expected simulated crash, got %v", err)
	}

	final := openEngine(t, root, nil)
	report, err := final.Reconcile(context.Background())
	if err != nil {
		t.Fatalf("final reconcile: %v", err)
	}
	if report.FinalVersion != 2 {
		t.Fatalf("final version = %d", report.FinalVersion)
	}
	assertConvergedToGolden(t, root, goldenV2Root, final, 2, goldenV2Manifest, goldenV2Hist)
}
