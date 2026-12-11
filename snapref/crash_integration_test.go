package snapref_test

import (
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strings"
	"testing"

	"prescreen.local/ps-fac1f5c682/snapref"
	"prescreen.local/ps-fac1f5c682/snapref/segstore"
)

// buildCrashAgent compiles the SIGKILL driver once per test binary.
func buildCrashAgent(t *testing.T) string {
	t.Helper()
	bin := filepath.Join(t.TempDir(), "crashagent")
	// Tests run with the package dir as cwd; locate the module root.
	root, err := filepath.Abs("..")
	if err != nil {
		t.Fatal(err)
	}
	cmd := exec.Command("go", "build", "-o", bin,
		filepath.Join(root, "snapref", "testdata", "crashagent"))
	cmd.Env = append(os.Environ(), "GOTOOLCHAIN=local")
	if out, err := cmd.CombinedOutput(); err != nil {
		t.Fatalf("build crashagent: %v\n%s", err, out)
	}
	return bin
}

func runCrashAgent(t *testing.T, bin, dir, mode string) {
	t.Helper()
	cmd := exec.Command(bin,
		"-dir", dir,
		"-cycles", "300",
		"-workers", "4",
		"-crash", mode)
	out, err := cmd.CombinedOutput()
	switch mode {
	case "none":
		if err != nil {
			t.Fatalf("clean run failed: %v\n%s", err, out)
		}
	default:
		// SIGKILL surfaces as signal: killed.
		if err == nil || !strings.Contains(err.Error(), "signal: killed") {
			t.Fatalf("expected SIGKILL, got err=%v output=%s", err, out)
		}
	}
}

// verifyPostCrashInvariants reopens both layers and checks that every
// recovered view still has its backing segment, while watermark and global
// version respect monotonicity across restarts.
func verifyPostCrashInvariants(t *testing.T, root string,
	prevGlobal, prevWatermark *uint64) {
	t.Helper()

	mgr, err := snapref.Open(snapref.Options{Directory: filepath.Join(root, "meta")})
	if err != nil {
		t.Fatalf("reopen snapref: %v", err)
	}
	defer mgr.Close()

	store, err := segstore.Open(root)
	if err != nil {
		t.Fatalf("reopen segstore: %v", err)
	}

	gv := mgr.CurrentVersion()
	wm := mgr.SafeWatermark()
	if gv < *prevGlobal {
		t.Fatalf("global version regressed: %d -> %d", *prevGlobal, gv)
	}
	if wm < *prevWatermark {
		t.Fatalf("watermark regressed: %d -> %d", *prevWatermark, wm)
	}
	if wm > gv {
		t.Fatalf("watermark %d above global %d", wm, gv)
	}

	for _, view := range mgr.ActiveViews() {
		if view.Version > gv {
			t.Fatalf("view %d pins %d above global %d",
				view.ID, view.Version, gv)
		}
		if view.Version < wm {
			t.Fatalf("view %d pins %d below durable watermark %d: "+
				"active view points at reclaimable version",
				view.ID, view.Version, wm)
		}
		ok, err := store.Has(view.Version)
		if err != nil {
			t.Fatalf("segment check: %v", err)
		}
		if !ok {
			t.Fatalf("conservation violated: live view %d version %d has no segment",
				view.ID, view.Version)
		}
	}

	// Every remaining segment below the watermark is stale but harmless
	// (deletion may have been interrupted); no live view references it.
	versions, err := store.Versions()
	if err != nil {
		t.Fatal(err)
	}
	live := map[uint64]bool{}
	for _, view := range mgr.ActiveViews() {
		live[view.Version] = true
	}
	for _, v := range versions {
		if v < wm && live[v] {
			t.Fatalf("reclaimed version %d still referenced by a live view", v)
		}
	}

	*prevGlobal = gv
	*prevWatermark = wm
}

func TestSIGKILLCrashConservation(t *testing.T) {
	if runtime.GOOS == "windows" {
		t.Skip("SIGKILL semantics are unix-specific")
	}
	bin := buildCrashAgent(t)
	root := t.TempDir()

	modes := []string{"mid", "flush", "reclaim", "mid", "reclaim", "none"}
	var prevGlobal, prevWatermark uint64
	for i, mode := range modes {
		t.Run(mode, func(t *testing.T) {
			runCrashAgent(t, bin, root, mode)
			verifyPostCrashInvariants(t, root, &prevGlobal, &prevWatermark)
		})
		if i == len(modes)-1 {
			break
		}
	}

	// A final clean open must also keep advancing without reusing versions.
	mgr, err := snapref.Open(snapref.Options{Directory: filepath.Join(root, "meta")})
	if err != nil {
		t.Fatal(err)
	}
	next, err := mgr.Bump()
	if err != nil {
		t.Fatal(err)
	}
	if next <= prevGlobal {
		t.Fatalf("post-crash bump %d did not advance past %d", next, prevGlobal)
	}
	if err := mgr.Close(); err != nil {
		t.Fatal(err)
	}
}

func TestRepeatedSIGKILLReopens(t *testing.T) {
	if runtime.GOOS == "windows" {
		t.Skip("SIGKILL semantics are unix-specific")
	}
	bin := buildCrashAgent(t)
	root := t.TempDir()

	var prevGlobal, prevWatermark uint64
	for i := 0; i < 5; i++ {
		runCrashAgent(t, bin, root, "reclaim")
		verifyPostCrashInvariants(t, root, &prevGlobal, &prevWatermark)
	}
}
