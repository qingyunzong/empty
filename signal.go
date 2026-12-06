package eviction

import "fmt"

// Signal identifies one of the multidimensional node resource signals watched
// by the eviction manager. The names match the Kubelet eviction configuration
// keys.
type Signal string

const (
	// SignalMemoryAvailable is the amount of available memory (bytes).
	SignalMemoryAvailable Signal = "memory.available"
	// SignalNodeFSAvailable is the available space on the node filesystem
	// holding kubelet data, container logs and local volumes (bytes).
	SignalNodeFSAvailable Signal = "nodefs.available"
	// SignalNodeFSInodesFree is the number of free inodes on the node
	// filesystem (count).
	SignalNodeFSInodesFree Signal = "nodefs.inodesFree"
	// SignalImageFSAvailable is the available space on the filesystem holding
	// container images and, when split, writable layers (bytes).
	SignalImageFSAvailable Signal = "imagefs.available"
	// SignalPIDAvailable is the number of available process IDs (count).
	SignalPIDAvailable Signal = "pid.available"
)

// AllSignals returns every supported signal in a stable priority order.
func AllSignals() []Signal {
	return []Signal{
		SignalMemoryAvailable,
		SignalNodeFSAvailable,
		SignalNodeFSInodesFree,
		SignalImageFSAvailable,
		SignalPIDAvailable,
	}
}

// Valid reports whether s is a recognized eviction signal.
func (s Signal) Valid() bool {
	for _, candidate := range AllSignals() {
		if s == candidate {
			return true
		}
	}
	return false
}

// Unit describes the native unit of a signal's observations and reclaim
// amounts.
type Unit int

const (
	// UnitBytes measures space/memory in bytes.
	UnitBytes Unit = iota
	// UnitCount measures discrete counts (inodes, PIDs).
	UnitCount
)

// Unit returns the native unit of the signal.
func (s Signal) Unit() Unit {
	switch s {
	case SignalNodeFSInodesFree, SignalPIDAvailable:
		return UnitCount
	default:
		return UnitBytes
	}
}

// ConditionType is a node pressure condition managed by the state machine.
type ConditionType string

const (
	ConditionMemoryPressure ConditionType = "MemoryPressure"
	ConditionDiskPressure   ConditionType = "DiskPressure"
	ConditionPIDPressure    ConditionType = "PIDPressure"
)

// AllConditions returns the managed conditions in stable order.
func AllConditions() []ConditionType {
	return []ConditionType{
		ConditionMemoryPressure,
		ConditionDiskPressure,
		ConditionPIDPressure,
	}
}

// ConditionForSignal maps a resource signal to the node condition it drives.
func ConditionForSignal(s Signal) ConditionType {
	switch s {
	case SignalMemoryAvailable:
		return ConditionMemoryPressure
	case SignalPIDAvailable:
		return ConditionPIDPressure
	case SignalNodeFSAvailable, SignalNodeFSInodesFree, SignalImageFSAvailable:
		return ConditionDiskPressure
	default:
		return ""
	}
}

// SignalsForCondition returns the signals that drive a condition.
func SignalsForCondition(c ConditionType) []Signal {
	switch c {
	case ConditionMemoryPressure:
		return []Signal{SignalMemoryAvailable}
	case ConditionPIDPressure:
		return []Signal{SignalPIDAvailable}
	case ConditionDiskPressure:
		return []Signal{SignalNodeFSAvailable, SignalNodeFSInodesFree, SignalImageFSAvailable}
	default:
		return nil
	}
}

// ConditionStatus is the status of a node condition.
type ConditionStatus string

const (
	ConditionUnknown ConditionStatus = "Unknown"
	ConditionTrue    ConditionStatus = "True"
	ConditionFalse   ConditionStatus = "False"
)

// SignalObservation is one sampled value for a signal. Available is the current
// free amount in the signal's native unit; Capacity is the total capacity used
// to resolve percentage thresholds. For absolute thresholds Capacity may be
// zero.
type SignalObservation struct {
	Available int64
	Capacity  int64
}

// NodeSnapshot is a consistent set of signal observations for one monitoring
// tick. Signals absent from the map leave the engine's previous timer state
// untouched.
type NodeSnapshot struct {
	Signals map[Signal]SignalObservation
}

// Observation is a convenience constructor for a single-signal snapshot.
func Observation(signal Signal, available, capacity int64) NodeSnapshot {
	return NodeSnapshot{Signals: map[Signal]SignalObservation{
		signal: {Available: available, Capacity: capacity},
	}}
}

// TriggerKind describes which threshold caused an eviction decision.
type TriggerKind string

const (
	// TriggerNone means no eviction threshold is active.
	TriggerNone TriggerKind = ""
	// TriggerHard means an immediate hard threshold was breached.
	TriggerHard TriggerKind = "Hard"
	// TriggerSoft means a soft threshold was breached for its grace period.
	TriggerSoft TriggerKind = "Soft"
)

// String renders the trigger kind for logs and reports.
func (t TriggerKind) String() string {
	if t == TriggerNone {
		return "none"
	}
	return string(t)
}

func validateSignalName(name string) (Signal, error) {
	s := Signal(name)
	if !s.Valid() {
		return "", fmt.Errorf("eviction: unknown signal %q (supported: %v)", name, AllSignals())
	}
	return s, nil
}
