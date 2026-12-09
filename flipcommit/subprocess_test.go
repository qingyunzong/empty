package flipcommit_test

import (
	"bytes"
	"context"
	"os"
	"os/exec"
	"testing"

	"prescreen.local/ps-5ccd1f8de7/flipcommit"
)

// TestCrashChildMain is the re-executed crash child. It is skipped during
// the parent test run and only activated through FLIPCOMMIT_CHILD.
func TestCrashChildMain(t *testing.T) {
	if os.Getenv("FLIPCOMMIT_CHILD") != "1" {
		t.Skip("subprocess crash child (activated by TestSubprocessCrashMatrix)")
	}
	root := os.Getenv("FLIPCOMMIT_ROOT")
	cut := flipcommit.Cut(os.Getenv("FLIPCOMMIT_CUT"))
	if root == "" || cut == "" {
		t.Fatal("missing FLIPCOMMIT_ROOT or FLIPCOMMIT_CUT")
	}

	controller := flipcommit.NewFaultController(flipcommit.FaultPlan{
		Cut:  cut,
		Mode: flipcommit.FaultKillProcess,
	})
	// Open the seeded root with injection inactive, then arm the merge cut.
	controller.SetActive(false)
	engine, err := flipcommit.Open(root, flipcommit.Config{
		BucketCount: testBuckets,
		Faults:      controller,
	})
	if err != nil {
		t.Fatalf("child Open: %v", err)
	}
	controller.SetActive(true)
	request := buildRequest(canonicalRetire(), canonicalNewShards(), controller)
	if _, err := engine.Merge(context.Background(), request); err == nil {
		t.Fatal("child merge completed without hitting the kill cut")
	}
	// The kill cut was not reached; exit nonzero so the parent fails.
	os.Exit(2)
}

// TestSubprocessCrashMatrix re-executes the test binary for every cut and
// SIGKILLs the child at the cut (no defers, no cleanup), then verifies
// recovery in the parent process converges to the golden state.
func TestSubprocessCrashMatrix(t *testing.T) {
	if testing.Short() {
		t.Skip("skipping real subprocess SIGKILL matrix in -short mode")
	}

	goldenV1Root, goldenV1Manifest, goldenV1Hist := goldenState(t, false)
	goldenV2Root, goldenV2Manifest, goldenV2Hist := goldenState(t, true)

	for _, cut := range flipcommit.AllCuts() {
		cut := cut
		t.Run(string(cut), func(t *testing.T) {
			root := t.TempDir()
			seedRoot(t, root)

			cmd := exec.Command(os.Args[0], "-test.run=^TestCrashChildMain$")
			cmd.Env = append(os.Environ(),
				"FLIPCOMMIT_CHILD=1",
				"FLIPCOMMIT_ROOT="+root,
				"FLIPCOMMIT_CUT="+string(cut),
			)
			var output bytes.Buffer
			cmd.Stdout = &output
			cmd.Stderr = &output
			if err := cmd.Run(); err == nil {
				t.Fatalf("crash child exited cleanly at %s\noutput:\n%s", cut, output.String())
			}

			recovered := openEngine(t, root, nil)
			report, err := recovered.Reconcile(context.Background())
			if err != nil {
				t.Fatalf("recovery Reconcile: %v\nchild output:\n%s", err, output.String())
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
