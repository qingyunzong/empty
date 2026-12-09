package flipcommit

import (
	"errors"
	"fmt"
	"os"
	"sync"
	"syscall"
)

// Cut names every pipeline point where fault injection can stop, fail or
// corrupt a commit. AllCuts returns the canonical ordered set exercised by
// the arbitrary-cut-point test matrix.
type Cut string

const (
	// CutTxnBegin is immediately after the transaction staging directory
	// is created.
	CutTxnBegin Cut = "txn_begin"
	// CutBuildStart is immediately before the caller's Build callback runs.
	CutBuildStart Cut = "build_start"
	// CutBuildWrite is triggered by the canonical test builder after its
	// first shard file is written, i.e. inside the half-product build.
	CutBuildWrite Cut = "build_write"
	// CutBuildDone is immediately after Build returns successfully.
	CutBuildDone Cut = "build_done"
	// CutArtifactPublish fires after each staged shard is renamed into
	// tables/ and once the directory is fsynced.
	CutArtifactPublish Cut = "artifact_publish"
	// CutLogAppend fires before the flip frame is written; the torn/corrupt
	// tail modes are synthesized at this cut.
	CutLogAppend Cut = "log_append"
	// CutLogCommitted fires after the commit frame is fully written and
	// fsynced: the transaction is durable from this instant on.
	CutLogCommitted Cut = "log_committed"
	// CutPointerFlip fires after the MANIFEST pointer rename and directory
	// fsync become visible.
	CutPointerFlip Cut = "pointer_flip"
	// CutHistStart fires before the histogram temp file is created.
	CutHistStart Cut = "hist_start"
	// CutHistTmpWritten fires after the histogram temp file is written and
	// fsynced but before its atomic rename.
	CutHistTmpWritten Cut = "hist_tmp_written"
	// CutHistCommitted fires after the histogram rename and directory
	// fsync.
	CutHistCommitted Cut = "hist_committed"
	// CutRetire fires after each retired old-table removal.
	CutRetire Cut = "retire"
	// CutCleanup fires at the start of the orphan sweep.
	CutCleanup Cut = "cleanup"
)

// AllCuts is the complete ordered cut list used by the fault matrix.
func AllCuts() []Cut {
	return []Cut{
		CutTxnBegin,
		CutBuildStart,
		CutBuildWrite,
		CutBuildDone,
		CutArtifactPublish,
		CutLogAppend,
		CutLogCommitted,
		CutPointerFlip,
		CutHistStart,
		CutHistTmpWritten,
		CutHistCommitted,
		CutRetire,
		CutCleanup,
	}
}

// FaultMode selects how a configured cut behaves.
type FaultMode int

const (
	// FaultNone disables injection.
	FaultNone FaultMode = iota
	// FaultError returns ErrFaultInjected at the cut so the pre-commit
	// rollback / post-commit reconciliation paths are exercised.
	FaultError
	// FaultCrash simulates power loss in-process: open handles are torn
	// down and ErrSimulatedCrash is returned; the engine instance must be
	// discarded and the directory reopened.
	FaultCrash
	// FaultTornLog writes only a prefix of the commit frame and then
	// simulates a crash, leaving a torn tail for recovery to truncate.
	FaultTornLog
	// FaultCorruptLog writes a complete frame whose payload checksum does
	// not match, forcing checksum-based tail rejection.
	FaultCorruptLog
	// FaultKillProcess sends SIGKILL to the current process. Used by the
	// subprocess crash tests for faithful power-loss semantics.
	FaultKillProcess
)

// String returns the stable machine-readable mode name.
func (m FaultMode) String() string {
	switch m {
	case FaultError:
		return "error"
	case FaultCrash:
		return "crash"
	case FaultTornLog:
		return "torn_log"
	case FaultCorruptLog:
		return "corrupt_log"
	case FaultKillProcess:
		return "kill_process"
	default:
		return "none"
	}
}

// FaultPlan targets one cut with one mode.
type FaultPlan struct {
	Cut  Cut
	Mode FaultMode
}

// FaultController is a goroutine-safe fault point controller. A nil
// *FaultController is usable and always passes through.
type FaultController struct {
	mu        sync.Mutex
	plan      FaultPlan
	hits      map[Cut]int
	CrashHook func()
	active    bool
}

// NewFaultController creates a controller armed with plan.
func NewFaultController(plan FaultPlan) *FaultController {
	return &FaultController{plan: plan, hits: make(map[Cut]int), active: true}
}

// SetActive turns injection on/off. A controller starts active; tests that
// want the initial Open recovery to run clean can deactivate it before
// Open and arm it immediately before driving the merge.
func (f *FaultController) SetActive(active bool) {
	if f == nil {
		return
	}
	f.mu.Lock()
	defer f.mu.Unlock()
	f.active = active
}

// Reset disables the plan and clears hit counters, allowing the same
// engine to run reconciliation without re-injecting the fault.
func (f *FaultController) Reset() {
	if f == nil {
		return
	}
	f.mu.Lock()
	defer f.mu.Unlock()
	f.plan = FaultPlan{Mode: FaultNone}
	f.hits = make(map[Cut]int)
}

// Plan returns a copy of the active plan.
func (f *FaultController) Plan() FaultPlan {
	if f == nil {
		return FaultPlan{}
	}
	f.mu.Lock()
	defer f.mu.Unlock()
	return f.plan
}

// HitCount reports how many times cut was observed.
func (f *FaultController) HitCount(cut Cut) int {
	if f == nil {
		return 0
	}
	f.mu.Lock()
	defer f.mu.Unlock()
	return f.hits[cut]
}

// Cut is the pipeline cut hook. It returns nil when the controller is
// inactive or the cut does not match the armed plan.
func (f *FaultController) Cut(cut Cut) error {
	if f == nil {
		return nil
	}
	f.mu.Lock()
	plan := f.plan
	active := f.active
	if !active || plan.Cut != cut || plan.Mode == FaultNone {
		f.mu.Unlock()
		return nil
	}
	f.hits[cut]++
	mode := plan.Mode
	hook := f.CrashHook
	f.mu.Unlock()

	switch mode {
	case FaultError:
		return fmt.Errorf("%w: cut=%s", ErrFaultInjected, cut)
	case FaultCrash:
		if hook != nil {
			hook()
		}
		return ErrSimulatedCrash
	case FaultKillProcess:
		killProcess()
		return ErrSimulatedCrash
	case FaultTornLog, FaultCorruptLog:
		// Synthesized by the log append step via LogTailFault.
		return nil
	default:
		return nil
	}
}

// LogTailFault reports whether CutLogAppend must synthesize a damaged tail.
func (f *FaultController) LogTailFault() (FaultMode, bool) {
	if f == nil {
		return FaultNone, false
	}
	f.mu.Lock()
	defer f.mu.Unlock()
	if f.plan.Cut == CutLogAppend &&
		(f.plan.Mode == FaultTornLog || f.plan.Mode == FaultCorruptLog) {
		return f.plan.Mode, true
	}
	return FaultNone, false
}

func killProcess() {
	_ = syscall.Kill(syscall.Getpid(), syscall.SIGKILL)
	os.Exit(137)
}

// Sentinel errors used by the engine and tests.
var (
	// ErrLocked is returned when another engine holds the directory flock.
	ErrLocked = errors.New("flipcommit: data directory is locked by another engine")
	// ErrFaultInjected wraps a configured FaultError cut.
	ErrFaultInjected = errors.New("flipcommit: fault injected at cut point")
	// ErrSimulatedCrash marks an in-process simulated power loss.
	ErrSimulatedCrash = errors.New("flipcommit: simulated power loss")
	// ErrClosed is returned when an engine is used after Close.
	ErrClosed = errors.New("flipcommit: engine closed")
	// ErrInvalidRequest marks a malformed merge request.
	ErrInvalidRequest = errors.New("flipcommit: invalid merge request")
	// ErrInconsistent marks unrecoverable committed-state divergence.
	ErrInconsistent = errors.New("flipcommit: committed state is inconsistent")
)
