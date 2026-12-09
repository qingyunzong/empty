package mvccwatermark

import "fmt"

// TombstoneVerdict is the retention decision for one delete marker.
type TombstoneVerdict int

const (
	// TombstoneRetain keeps the tombstone in its current layer.
	TombstoneRetain TombstoneVerdict = iota

	// TombstoneDropPropagated removes this layer's copy because a durable
	// equivalent tombstone already exists in a lower layer.
	TombstoneDropPropagated

	// TombstoneDropReclaimed removes the tombstone together with all older
	// values that could be exposed after the delete boundary.
	TombstoneDropReclaimed
)

// Retain reports whether the marker must remain.
func (v TombstoneVerdict) Retain() bool {
	return v == TombstoneRetain
}

// Drop reports whether the marker may be removed.
func (v TombstoneVerdict) Drop() bool {
	return v != TombstoneRetain
}

// String returns a stable human-readable decision name.
func (v TombstoneVerdict) String() string {
	switch v {
	case TombstoneRetain:
		return "retain"
	case TombstoneDropPropagated:
		return "drop-propagated"
	case TombstoneDropReclaimed:
		return "drop-reclaimed"
	default:
		return fmt.Sprintf("unknown(%d)", int(v))
	}
}

// TombstoneInput describes the cross-layer state needed to judge a delete marker.
type TombstoneInput struct {
	// Key is the user key protected by the tombstone.
	Key string

	// TombstoneSeq is the commit sequence of the delete marker.
	TombstoneSeq Seq

	// Layer is the current layer index. Higher values mean lower/older layers.
	Layer int

	// Bottommost reports whether the marker is in the final storage layer.
	Bottommost bool

	// LowerTombstonePropagated reports that an equivalent durable delete marker
	// already exists in a lower layer covering older history.
	LowerTombstonePropagated bool

	// OlderValueRemains reports that a live older PUT value remains in a layer
	// not covered by the current removal.
	OlderValueRemains bool

	// AllOlderVersionsReclaimed reports that this compaction removes every older
	// version needed to reconstruct the key before the delete.
	AllOlderVersionsReclaimed bool

	// AllLayersCompacted reports that the current GC operation atomically
	// reconciles every layer containing older versions.
	AllLayersCompacted bool

	// Watermark is the safe registry watermark. NoWatermark means no active
	// snapshot is known.
	Watermark Seq
}

// TombstoneDecision contains the verdict and an audit reason.
type TombstoneDecision struct {
	Verdict TombstoneVerdict
	Reason  string
}

// EvaluateTombstone applies the cross-layer retention invariant.
//
// A tombstone is never dropped merely because the registry watermark is high.
// If an older PUT remains below it and no lower tombstone has been propagated,
// dropping the marker would let the old value resurrect. A watermark check is
// required only when the tombstone and all older history are reclaimed together.
func EvaluateTombstone(input TombstoneInput) TombstoneDecision {
	if input.TombstoneSeq == InvalidSeq {
		return TombstoneDecision{
			Verdict: TombstoneRetain,
			Reason:  "invalid tombstone sequence",
		}
	}

	if input.LowerTombstonePropagated {
		return TombstoneDecision{
			Verdict: TombstoneDropPropagated,
			Reason:  "durable equivalent tombstone exists in a lower layer",
		}
	}

	if input.OlderValueRemains {
		return TombstoneDecision{
			Verdict: TombstoneRetain,
			Reason:  "older PUT value remains in an uncovered lower layer",
		}
	}

	if !input.Bottommost && !input.AllLayersCompacted {
		return TombstoneDecision{
			Verdict: TombstoneRetain,
			Reason:  "tombstone is above the bottommost layer and lower history may remain",
		}
	}

	if !input.AllOlderVersionsReclaimed {
		return TombstoneDecision{
			Verdict: TombstoneRetain,
			Reason:  "all older versions have not been reclaimed in this compaction",
		}
	}

	if input.Watermark < input.TombstoneSeq {
		return TombstoneDecision{
			Verdict: TombstoneRetain,
			Reason:  "an active or in-flight snapshot may still observe the pre-delete value",
		}
	}

	return TombstoneDecision{
		Verdict: TombstoneDropReclaimed,
		Reason:  "all older history is reclaimed and no snapshot can see the pre-delete value",
	}
}

// DecideTombstone is the boolean-free verdict form of EvaluateTombstone.
func DecideTombstone(input TombstoneInput) TombstoneVerdict {
	return EvaluateTombstone(input).Verdict
}

// ShouldRetainTombstone reports whether EvaluateTombstone requires retention.
func ShouldRetainTombstone(input TombstoneInput) bool {
	return EvaluateTombstone(input).Verdict.Retain()
}
